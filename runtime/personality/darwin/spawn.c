// Darwin posix_spawn, sandbox references, mac_syscall, signals, SysV IPC, and fileports.
// Split from personality/darwin/syscall.c (shared internal helpers in personality/darwin/internal.h).

#include "personality/darwin/internal.h"
#include "personality/darwin/shared.h"
#include "abi/darwin/sandbox.h"
#include "core/linux_errno.h"
#include "core/event/epoll.h"
#include "core/event/kernel_lock.h"
#include "core/fd/sys_file.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/net/unix_socket.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    DARWIN_SPAWN_DEFAULT_SIGNALS = 4, DARWIN_SPAWN_SIGNAL_MASK = 8,
    DARWIN_SPAWN_SETPGROUP = 0x0002, DARWIN_SPAWN_SETEXEC = 0x0040, DARWIN_SPAWN_CLOEXEC_DEFAULT = 0x4000,
    DARWIN_SPAWN_OPEN = 0, DARWIN_SPAWN_CLOSE = 1, DARWIN_SPAWN_DUP2 = 2, DARWIN_SPAWN_INHERIT = 3,
    DARWIN_SPAWN_CHDIR = 5, DARWIN_SPAWN_FCHDIR = 6,
};

_Static_assert(sizeof(DarwinSpawnFileAction) == 1040 && offsetof(DarwinSpawnFileAction, path) == 14 &&
               offsetof(DarwinSpawnFileAction, directory) == 8, "Darwin spawn file action layout");

static int darwin_spawn_files(KernelFiles *kernel_files, const DarwinSpawnRequest *request, uint64_t *replaced) {
    GuestFdTable *files = kernel_files->table;
    if (request->flags & DARWIN_SPAWN_CLOEXEC_DEFAULT)
        for (int fd = guest_fd_next(files, 0); fd >= 0; fd = guest_fd_next(files, fd + 1))
            guest_fd_set_flags(files, fd, GUEST_FD_CLOEXEC);
    for (uint32_t i = 0; i < request->file_count; ++i) {
        const DarwinSpawnFileAction *action = &request->files[i];
        int target = -1;
        int error;
        switch (action->type) {
        case DARWIN_SPAWN_OPEN: {
            uint64_t flags;
            error = darwin_open_flags((uint32_t)action->flags_or_target, &flags);
            if (error) return error;
            if (flags & KOPEN_CREAT) return -LINUX_EOPNOTSUPP;
            GuestFileDescription *opened;
            error = kernel_files_open_action(kernel_files, action->path, flags, &opened);
            if (!error) error = guest_fd_install_file(files, action->fd, opened, 0);
            target = action->fd;
            break;
        }
        case DARWIN_SPAWN_CLOSE:
            error = guest_fd_close(files, action->fd);
            target = action->fd;
            break;
        case DARWIN_SPAWN_DUP2:
            error = action->fd == action->flags_or_target ? guest_fd_set_flags(files, action->fd, 0) :
                    guest_fd_dup_exact(files, action->fd, action->flags_or_target, 0);
            if (action->fd != action->flags_or_target) target = action->flags_or_target;
            break;
        case DARWIN_SPAWN_INHERIT:
            error = guest_fd_set_flags(files, action->fd, 0);
            break;
        case DARWIN_SPAWN_CHDIR:
            error = kernel_files_chdir(kernel_files, action->directory);
            break;
        case DARWIN_SPAWN_FCHDIR:
            error = kernel_files_fchdir(kernel_files, action->fd);
            break;
        default: return -LINUX_EOPNOTSUPP;
        }
        if (error < 0) return error;
        if (replaced && target >= 0) replaced[target / 64] |= UINT64_C(1) << (target % 64);
    }
    return 0;
}

int kernel_darwin_spawn_apply(KernelTask *task, const DarwinSpawnRequest *request) {
    KernelProcessTable *table = kernel_cred_table(task->process);
    if (request->disclaim_responsibility && !table) return -LINUX_EOPNOTSUPP;
    if (request->coalitions.id[0] || request->coalitions.id[1]) {
        int error = kernel_ptable_join_spawn_coalitions(table, task->process->pid, &request->coalitions);
        if (error) return error;
    }
    int error = 0;
    if (request->file_count || (request->flags & DARWIN_SPAWN_CLOEXEC_DEFAULT)) {
        if (request->set_exec) {
            GuestFdTable *staged = calloc(1, sizeof(*staged));
            if (!staged) return -LINUX_ENOMEM;
            if (guest_fd_table_copy((task->process->files ? task->process->files->table : NULL), staged)) {
                free(staged);
                return -LINUX_ENOMEM;
            }
            // SETEXEC runs in the caller. A later failed action must not
            // leave it in a different directory or with altered descriptors.
            KernelFiles *current = task->process->files;
            int change_dir = 0;
            for (uint32_t i = 0; i < request->file_count; ++i)
                if (request->files[i].type == DARWIN_SPAWN_CHDIR || request->files[i].type == DARWIN_SPAWN_FCHDIR)
                    change_dir = 1;
            KernelFiles files = {0};
            error = kernel_files_inherit(current, &files, staged, !change_dir);
            uint64_t *replaced = calloc(GUEST_FD_BITMAP_WORDS, sizeof(*replaced));
            if (!error && !replaced) error = -LINUX_ENOMEM;
            if (!error) error = darwin_spawn_files(&files, request, replaced);
            if (!error && !current) error = -LINUX_EBADF; // no table to commit the actions to
            if (error) guest_fd_table_close_all(staged);
            else {
                guest_fd_table_commit_copy(current->table, staged, replaced);
                if (change_dir) {
                    KernelFsContext *old = current->fs;
                    current->fs = files.fs;
                    files.fs = old;
                }
            }
            kernel_files_release(&files);
            free(replaced);
            free(staged);
        } else {
            error = darwin_spawn_files(task->process->files, request, NULL);
        }
    }
    if (error) return error;
    if (request->disclaim_responsibility) kernel_ptable_darwin_responsibility_on_exec(table, task->process->pid, 1);
    if (request->set_bootstrap) kernel_darwin_state(task->process)->bootstrap = request->bootstrap;
    if (request->set_registered) {
        DarwinAbiState *dstate = kernel_darwin_state(task->process);
        for (size_t i = 0; i < 3; ++i) {
            uint32_t prev = dstate->registered_ports[i];
            dstate->registered_ports[i] = 0;
            if (prev) {
                DarwinPort *p = darwin_port(dstate, prev);
                if (p) darwin_mach_forget_unreferenced(dstate, p);
            }
        }
        for (size_t i = 0; i < request->registered_count && i < 3; ++i) {
            if (request->registered_channels[i])
                dstate->registered_ports[i] = darwin_mach_import(dstate, request->registered_channels[i], 0);
        }
    }
    if (request->flags & DARWIN_SPAWN_DEFAULT_SIGNALS)
        kernel_signal_default_mask(task, kernel_darwin_signal_mask(request->default_signals, 0));
    if (request->flags & DARWIN_SPAWN_SIGNAL_MASK)
        kernel_signal_swap_mask(task, kernel_darwin_signal_mask(request->signal_mask, 0));
    if (request->flags & DARWIN_SPAWN_SETPGROUP) {
        GuestSyscall pg = {.number = 154, .args = {0, (uint64_t)(int64_t)request->pgroup}};
        kernel_darwin_linux_syscall(task, &pg);
    }
    if (request->audit_session >= 100000) {
        DarwinAuditInfo info = darwin_audit_info(task);
        info.session = request->audit_session;
        darwin_audit_sync_initial_flag(&info);
        kernel_darwin_state(task->process)->audit = info;
    }
    if (request->flags & 0x0400 /* POSIX_SPAWN_SETSID */) {
        GuestSyscall sid = {.number = 157};
        kernel_darwin_linux_syscall(task, &sid);
    }
    if (request->set_login && table) {
        char login[KERNEL_DARWIN_LOGIN_BYTES] = {0};
        memcpy(login, request->login, sizeof(login));
        login[sizeof(login) - 1] = '\0';
        (void)kernel_ptable_darwin_login(table, task->process->pid, login, 1);
    }
    if (request->set_groups || request->set_gid || request->set_uid) {
        KernelCredentials cred = *kernel_task_cred(task);
        uint32_t root = kernel_cred_canonical_id(task, KERNEL_UID_MAP, 0);
        if (request->set_groups) {
            uint32_t mapped[16];
            size_t count = request->ngroups <= 16 ? request->ngroups : 16;
            for (size_t i = 0; i < count; ++i) {
                mapped[i] = kernel_cred_canonical_id(task, KERNEL_GID_MAP, request->groups[i]);
                if (mapped[i] == UINT32_MAX) return -LINUX_EINVAL;
            }
            error = kernel_cred_setgroups(&cred, mapped, count);
            if (error) return error;
        }
        if (request->set_gid) {
            uint32_t g = kernel_cred_canonical_id(task, KERNEL_GID_MAP, request->gid);
            if (g == UINT32_MAX) return -LINUX_EINVAL;
            error = kernel_cred_setresgid(&cred, g, g, g);
            if (error) return error;
        }
        if (request->set_uid) {
            uint32_t u = kernel_cred_canonical_id(task, KERNEL_UID_MAP, request->uid);
            if (u == UINT32_MAX) return -LINUX_EINVAL;
            error = kernel_cred_setresuid(&cred, u, u, u, root);
            if (error) return error;
        }
        kernel_cred_commit(task, &cred);
    }
    return 0;
}

static int darwin_spawn_ports(KernelTask *task, uint64_t address, uint64_t size, DarwinSpawnRequest *request,
                              uint32_t names[DARWIN_SPAWN_PORT_ACTION_MAX], uint32_t *count) {
    const GuestMemory *memory = task->process->memory;
    DarwinSpawnPortActions header;
    if (size < sizeof(header)) return -LINUX_EINVAL;
    if (guest_copy_in(memory, address, &header, sizeof(header))) return -LINUX_EFAULT;
    if (header.count > header.allocated || header.count > DARWIN_SPAWN_PORT_ACTION_MAX ||
        size != sizeof(header) + (uint64_t)header.count * sizeof(DarwinSpawnPortAction)) return -LINUX_EINVAL;

    DarwinSpawnPortAction actions[DARWIN_SPAWN_PORT_ACTION_MAX];
    if (header.count && guest_copy_in(memory, address + sizeof(header), actions, header.count * sizeof(actions[0])))
        return -LINUX_EFAULT;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    for (uint32_t i = 0; i < header.count; ++i) {
        const DarwinSpawnPortAction *action = &actions[i];
        uint32_t name = action->name;
        DarwinPort *port = darwin_port(state, name);
        if (action->type == DARWIN_SPAWN_SPECIAL_PORT) {
            if (action->which == DARWIN_TASK_BOOTSTRAP_PORT) {
                if (request->set_exec && port && port->kind == DARWIN_PORT_RECEIVE) return -LINUX_EOPNOTSUPP;
                int error = darwin_resolve_bootstrap(task, name, &request->bootstrap);
                if (error) return error == DARWIN_KERN_NOT_SUPPORTED ? -LINUX_EOPNOTSUPP : -LINUX_EINVAL;
                request->set_bootstrap = 1;
            }
            continue;
        }
        if (action->type == DARWIN_SPAWN_REGISTERED_PORTS) {
            if (request->registered_count >= 3) return -LINUX_EINVAL;
            if (request->set_exec && port && port->kind == DARWIN_PORT_RECEIVE) return -LINUX_EOPNOTSUPP;
            uint32_t channel = 0;
            int error = darwin_resolve_special_channel(task, name, &channel);
            if (error) return error == DARWIN_KERN_NOT_SUPPORTED ? -LINUX_EOPNOTSUPP : -LINUX_EINVAL;
            request->registered_channels[request->registered_count++] = channel;
            request->set_registered = 1;
            continue;
        }
        if (action->type == 1 /* PSPA_EXCEPTION */) {
            continue;
        }
        if (action->type == DARWIN_SPAWN_AU_SESSION) {
            if (name == DARWIN_AUDIT_SESSION && state->audit_refs) {
                request->audit_session = darwin_audit_info(task).session;
                continue;
            }
            if (port && port->kind == DARWIN_PORT_AUDIT_SESSION && port->send_refs) {
                request->audit_session = port->watch_pid;
                continue;
            }
            return -LINUX_EINVAL;
        }
        if (action->type != DARWIN_SPAWN_WATCHPORT || request->set_exec) return -LINUX_EOPNOTSUPP;
        if (!name || name == UINT32_MAX) continue; // MACH_PORT_NULL or MACH_PORT_DEAD
        uint32_t *system = darwin_system_send_refs(state, name);
        if (!((port && port->send_refs) || (system && *system))) return -LINUX_EINVAL;
        if (!port || port->kind != DARWIN_PORT_RECEIVE) return -LINUX_EOPNOTSUPP;
        names[(*count)++] = name;
    }
    return 0;
}

static void darwin_spawn_attach_watchports(KernelTask *task, int32_t child, const uint32_t *names, uint32_t count) {
    KernelProcessTable *table = kernel_cred_table(task->process);
    if (!count || !table) return;
    int32_t pid = kernel_ptable_pid_resolve(table, task->process->pid, child);
    KernelPidRecord record;
    if (!pid || kernel_ptable_get(table, pid, &record) || record.state == KERNEL_PID_ZOMBIE ||
        record.kind != KERNEL_PID_PROCESS || record.parent != task->process->pid) return;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    kernel_darwin_abi_lock(task->process);
    for (uint32_t i = 0; i < count; ++i) {
        DarwinPort *port = kernel_darwin_receive_port(state, names[i]);
        if (port) {
            port->watch_pid = pid;
            port->watch_identity = record.identity;
        }
    }
    kernel_darwin_abi_unlock(task->process);
}

static int darwin_spawn_mac(const GuestMemory *memory, uint64_t address, uint64_t size, DarwinSpawnRequest *request) {
    struct { uint32_t allocated, count; } header;
    if (size < sizeof(header)) return -LINUX_EINVAL;
    if (guest_copy_in(memory, address, &header, sizeof(header))) return -LINUX_EFAULT;
    if (header.count > header.allocated || header.count > 16 ||
        size != sizeof(header) + (uint64_t)header.count * sizeof(DarwinSpawnMacExtension)) return -LINUX_EINVAL;
    if (!header.count) return 0;
    for (uint32_t i = 0; i < header.count; ++i) {
        DarwinSpawnMacExtension extension;
        if (guest_copy_in(memory, address + sizeof(header) + (uint64_t)i * sizeof(extension),
                          &extension, sizeof(extension)))
            return -LINUX_EFAULT;
        if (!strncmp(extension.policy, "Quarantine", sizeof(extension.policy))) {
            if (extension.size == sizeof(DarwinSpawnResponsibility)) {
                // libquarantine's responsibility_spawnattrs_setdisclaim emits this record.
                DarwinSpawnResponsibility policy;
                if (guest_copy_in(memory, extension.data, &policy, sizeof(policy))) return -LINUX_EFAULT;
                if (policy.version != 1 || policy.size != sizeof(policy) || policy.disclaim > 1 ||
                    policy.reserved[0] || policy.reserved[1] || policy.reserved[2]) return -LINUX_EOPNOTSUPP;
                request->disclaim_responsibility = policy.disclaim;
            }
        } else if (!strncmp(extension.policy, "Sandbox", sizeof(extension.policy)) ||
                   !strncmp(extension.policy, "AMFI", sizeof(extension.policy))) {
            // ExtensionKit / xpcproxy passes Sandbox container and AMFI launch-constraint
            // extensions when spawning .appex services; accept them without failing spawn.
        } else {
            return -LINUX_EOPNOTSUPP;
        }
    }
    return 0;
}

typedef struct {
    KernelTask *task;
    const char *label;
    DarwinVaultLabel pending;
} DarwinStorageRequest;

static int darwin_check_storage_scope(void *context, const char *path, const char *mount_path,
                                      const KernelStat *status) {
    DarwinStorageRequest *request = context;
    KernelTask *task = request->task;
    const char *relative = kernel_path_below(path, "/private/var/folders");
    if (!relative || !*relative) return -LINUX_EPERM;
    if (kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid) != 0) {
        if (!darwin_user_vault(task, path, status, request->label)) return -LINUX_EPERM;
        size_t path_len = strlen(path);
        if (path_len >= sizeof(request->pending.root_path)) return -LINUX_ENAMETOOLONG;
        request->pending = (DarwinVaultLabel){.dev = status->dev, .ino = status->ino, .owner = status->uid};
        strcpy(request->pending.name, request->label);
        memcpy(request->pending.root_path, path, path_len + 1);
    }
    const KernelProcess *process = task->process;
    const DarwinSandboxFile file = {.path = path, .mount_path = mount_path, .mode = 0040000};
    int access = kernel_ptable_darwin_sandbox_file(kernel_cred_table(process), process->pid,
                                                  KERNEL_POLICY_WRITE_XATTR, &file);
    return access > 0 ? -LINUX_EPERM : access;
}

static void darwin_hex_encode(const uint8_t *bytes, size_t nbytes, char *out) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0; i < nbytes; ++i) {
        out[i * 2] = digits[bytes[i] >> 4];
        out[i * 2 + 1] = digits[bytes[i] & 15];
    }
    out[nbytes * 2] = 0;
}

static int darwin_canonicalize_extension_path(KernelFiles *files, const char *path, int follow,
                                              int prefix_match, char out[DARWIN_PATH_MAX],
                                              const char **mount_path) {
    *mount_path = NULL;
    if (!files) {
        size_t len = strlen(path);
        if (len >= DARWIN_PATH_MAX) return -LINUX_ENAMETOOLONG;
        memcpy(out, path, len + 1);
        return 0;
    }
    KernelPath resolved;
    int error = kernel_path_resolve(files, KERNEL_AT_FDCWD, path,
                                    follow ? KERNEL_PATH_FOLLOW : 0, &resolved);
    if (!error) {
        error = kernel_path_guest_name(&resolved, out, DARWIN_PATH_MAX);
        if (!error) *mount_path = kernel_mount_relative_path(resolved.mount, out);
        kernel_path_release(&resolved);
        return error;
    }
    if (!prefix_match || error != -LINUX_ENOENT) return error;
    // SANDBOX_EXTENSION_PREFIXMATCH allows issuing an extension for a path whose leaf
    // does not yet exist; resolve the longest existing ancestor so symlinks like /var -> /private/var
    // match canonicalized sandbox rules.
    char prefix[DARWIN_PATH_MAX];
    size_t len = strlen(path);
    if (len >= sizeof(prefix)) return -LINUX_ENAMETOOLONG;
    memcpy(prefix, path, len + 1);
    while (len > 1 && prefix[len - 1] == '/') prefix[--len] = 0;
    size_t cut = len;
    while (cut > 0) {
        while (cut > 0 && prefix[cut - 1] != '/') --cut;
        size_t ancestor_len = cut > 1 ? cut - 1 : 1;
        char saved = prefix[ancestor_len];
        prefix[ancestor_len] = 0;
        error = kernel_path_resolve(files, KERNEL_AT_FDCWD, prefix, KERNEL_PATH_FOLLOW, &resolved);
        prefix[ancestor_len] = saved;
        if (!error) {
            char base[DARWIN_PATH_MAX];
            error = kernel_path_guest_name(&resolved, base, sizeof(base));
            const KernelMount *mount = resolved.mount;
            kernel_path_release(&resolved);
            if (error) return error;
            const char *suffix = path + (cut > 1 ? cut - 1 : 0);
            size_t base_len = strlen(base), suffix_len = strlen(suffix);
            if (base_len == 1 && base[0] == '/' && suffix[0] == '/') base_len = 0;
            if (base_len + suffix_len >= DARWIN_PATH_MAX) return -LINUX_ENAMETOOLONG;
            memcpy(out, base, base_len);
            memcpy(out + base_len, suffix, suffix_len + 1);
            *mount_path = kernel_mount_relative_path(mount, out);
            return 0;
        }
        if (error != -LINUX_ENOENT) return error;
        if (cut <= 1) break;
        --cut;
    }
    return -LINUX_ENOENT;
}

// Handles container extensions (25A362) and app-sandbox file extensions issued by system agents.
// The opaque text is generated inside this instance and is never passed to the host sandbox.
static int darwin_container_extension(KernelTask *task, const DarwinHost *darwin, unsigned op, uint64_t address) {
    const GuestMemory *memory = task->process->memory;
    KernelProcessTable *table = kernel_cred_table(task->process);
    int32_t pid = task->process->pid;
    char token[KERNEL_DARWIN_CONTAINER_TOKEN];
    if (op == DARWIN_SANDBOX_EXTENSION_RELEASE) {
        struct { uint64_t handle, reserved[2]; } request;
        if (guest_copy_in(memory, address, &request, sizeof(request))) return -LINUX_EFAULT;
        if (request.reserved[0] || request.reserved[1]) return -LINUX_ENOSYS;
        int result = kernel_ptable_release_darwin_container(table, pid, request.handle);
        if (result == -LINUX_EINVAL) result = kernel_ptable_release_darwin_extension(table, pid, request.handle);
        return result;
    }
    if (!darwin->entropy) return -LINUX_ENOSYS;
    if (op == DARWIN_SANDBOX_EXTENSION_CONSUME) {
        struct { uint64_t text, length, output; } request;
        if (guest_copy_in(memory, address, &request, sizeof(request))) return -LINUX_EFAULT;
        char ext[KERNEL_DARWIN_FILE_EXTENSION_TOKEN];
        int is_container = request.length == sizeof(token);
        if (!is_container && request.length != sizeof(ext)) {
            if (darwin->diag_log) darwin->diag_log("sandbox_ext_consume_len", request.length, pid, 0);
            return -LINUX_ENOSYS;
        }
        if (is_container) {
            if (guest_copy_in(memory, request.text, token, sizeof(token))) return -LINUX_EFAULT;
            if (token[sizeof(token) - 1]) return -LINUX_EINVAL;
        } else {
            if (guest_copy_in(memory, request.text, ext, sizeof(ext))) return -LINUX_EFAULT;
            if (ext[sizeof(ext) - 1]) return -LINUX_EINVAL;
        }
        uint64_t handle;
        // Check output before consuming. A rejected token must leave the result untouched.
        if (guest_memory_prefix(memory, (GuestAddress){request.output}, sizeof(handle), GUEST_WRITE) != sizeof(handle))
            return -LINUX_EFAULT;
        darwin->entropy(&handle, sizeof(handle));
        handle = (handle & INT64_MAX) | 1;
        int result = is_container ? kernel_ptable_consume_darwin_container(table, pid, token, handle)
                                  : kernel_ptable_consume_darwin_extension(table, pid, ext, handle);
        if (result) return result;
        return guest_copy_out(memory, request.output, &handle, sizeof(handle));
    }
    struct { uint64_t name, kind, path, flags, output, pid, version; } request;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return -LINUX_EFAULT;
    char name[128], path[DARWIN_PATH_MAX];
    int error = guest_copy_string(memory, request.name, name, sizeof(name));
    if (error) return error;
    if (!strcmp(name, "com.apple.sandbox.container")) {
        if (request.kind || (request.flags & ~0x3c076u)) return -LINUX_ENOSYS;
        if (!request.pid || request.pid > INT32_MAX || !request.version || request.version > INT32_MAX)
            return -LINUX_EINVAL;
        if (!darwin_has_entitlement(task, "com.apple.private.security.appcontainer-authority")) return -LINUX_EPERM;
        error = guest_copy_string(memory, request.path, path, sizeof(path));
        if (error) return error;
        char canonical[DARWIN_PATH_MAX];
        const char *mount_path = NULL;
        int follow = (request.flags & 0x0020u) == 0; // SANDBOX_EXTENSION_NOFOLLOW
        error = darwin_canonicalize_extension_path(task->process->files, path, follow, 0, canonical, &mount_path);
        if (error) return error;
        if (kernel_ptable_darwin_container_registered(table, canonical)) {
            if (guest_memory_prefix(memory, (GuestAddress){request.output}, sizeof(token), GUEST_WRITE) != sizeof(token))
                return -LINUX_EFAULT;
            uint8_t bytes[(sizeof(token) - 1) / 2];
            darwin->entropy(bytes, sizeof(bytes));
            darwin_hex_encode(bytes, sizeof(bytes), token);
            error = kernel_ptable_issue_darwin_container(table, pid, (int32_t)request.pid, (uint32_t)request.version, canonical, token);
            if (!error) return guest_copy_out(memory, request.output, token, sizeof(token));
            return error;
        }
        // Unregistered container classes (e.g. DaemonData in /Library/Daemon Containers/<UUID>/Data)
        // are issued by containermanagerd as scoped read-write file extensions.
        char ext[KERNEL_DARWIN_FILE_EXTENSION_TOKEN];
        if (guest_memory_prefix(memory, (GuestAddress){request.output}, sizeof(ext), GUEST_WRITE) != sizeof(ext))
            return -LINUX_EFAULT;
        uint8_t ext_bytes[(sizeof(ext) - 1) / 2];
        darwin->entropy(ext_bytes, sizeof(ext_bytes));
        darwin_hex_encode(ext_bytes, sizeof(ext_bytes), ext);
        error = kernel_ptable_issue_darwin_extension(table, pid, (int32_t)request.pid, (uint32_t)request.version, canonical, 1, ext);
        if (error) return error;
        return guest_copy_out(memory, request.output, ext, sizeof(ext));
    }
    // Accept macOS SANDBOX_EXTENSION_{CANONICAL,PREFIXMATCH,NO_REPORT,NOFOLLOW,NO_STORAGE_CLASS,USER_INTENT,MACL_LEARNING}
    // plus internal target flags (_to_self 0x10000, _to_process 0x20000) for file extension classes.
    if (request.kind || (request.flags & ~0x3c076u)) {
        if (darwin->diag_log) darwin->diag_log("sbx_ext_flags", request.flags, request.kind, 0);
        return -LINUX_ENOSYS;
    }
    if (((request.flags & 0x10000u) && (!request.pid || request.pid > INT32_MAX)) ||
        ((request.flags & 0x20000u) && (!request.version || request.version > INT32_MAX)))
        return -LINUX_EINVAL;
    error = guest_copy_string(memory, request.path, path, sizeof(path));
    if (error) return error;
    if (*path != '/') return -LINUX_EINVAL;
    char canonical[DARWIN_PATH_MAX];
    const char *mount_path = NULL;
    int follow = (request.flags & 0x0020u) == 0;       // SANDBOX_EXTENSION_NOFOLLOW
    int prefix_match = (request.flags & 0x0004u) != 0; // SANDBOX_EXTENSION_PREFIXMATCH
    error = darwin_canonicalize_extension_path(task->process->files, path, follow, prefix_match, canonical, &mount_path);
    if (error) return error;
    int read_only = !strcmp(name, "com.apple.app-sandbox.read");
    int writable = !strcmp(name, "com.apple.app-sandbox.read-write");
    int is_app_group = !strcmp(name, "com.apple.sandbox.application-group");
    if (!(is_app_group && darwin_has_entitlement(task, "com.apple.private.security.appcontainer-authority"))) {
        const DarwinSandboxFile file = {.path = canonical, .mount_path = mount_path, .mode = 0040000};
        unsigned sbx_op = writable ? KERNEL_POLICY_WRITE_DATA : KERNEL_POLICY_READ_DATA;
        int access = kernel_ptable_darwin_sandbox_file(table, pid, sbx_op, &file);
        if (access) return access < 0 ? access : -LINUX_EPERM;
    }
    char ext[KERNEL_DARWIN_FILE_EXTENSION_TOKEN];
    if (guest_memory_prefix(memory, (GuestAddress){request.output}, sizeof(ext), GUEST_WRITE) != sizeof(ext))
        return -LINUX_EFAULT;
    uint8_t bytes[(sizeof(ext) - 1) / 2];
    darwin->entropy(bytes, sizeof(bytes));
    darwin_hex_encode(bytes, sizeof(bytes), ext);
    int32_t target_pid = (request.flags & (0x10000u | 0x20000u)) ? (int32_t)request.pid : 0;
    uint32_t target_version = (request.flags & 0x20000u) ? (uint32_t)request.version : 0;
    error = kernel_ptable_issue_darwin_extension(table, pid, target_pid, target_version, canonical, !read_only, ext);
    if (error) return error;
    return guest_copy_out(memory, request.output, ext, sizeof(ext));
}

static int darwin_register_app_container(KernelTask *task, uint64_t address) {
    // libsystem_sandbox on 25A362 supplies one sign-extended descriptor.
    uint64_t fd;
    if (guest_copy_in(task->process->memory, address, &fd, sizeof(fd))) return -LINUX_EFAULT;
    if (fd > INT32_MAX) return -LINUX_EBADF;
    if (!darwin_has_entitlement(task, "com.apple.private.security.appcontainer-authority")) return -LINUX_EPERM;
    KernelStat status;
    char path[DARWIN_PATH_MAX];
    int error = kernel_files_directory_info(task->process->files, (int)fd, path, sizeof(path), &status);
    if (error) return error;
    uint32_t euid = kernel_task_cred(task)->euid;
    if (status.uid != euid && euid != 0) return -LINUX_EPERM;
    return kernel_ptable_register_darwin_container(kernel_cred_table(task->process), task->process->pid,
                                                   status.uid, path);
}

static int darwin_check_app_container(KernelTask *task, uint64_t address) {
    struct { uint64_t fd, out_ptr, reserved; } req;
    if (guest_copy_in(task->process->memory, address, &req, sizeof(req))) return -LINUX_EFAULT;
    if (req.fd > INT32_MAX) return -LINUX_EBADF;
    if (!req.out_ptr) return -LINUX_EINVAL;
    KernelStat status;
    char path[DARWIN_PATH_MAX];
    int error = kernel_files_directory_info(task->process->files, (int)req.fd, path, sizeof(path), &status);
    if (error) return error;
    uint8_t flags = kernel_ptable_darwin_container_registered(kernel_cred_table(task->process), path) ? 1u : 0u;
    return guest_copy_out(task->process->memory, req.out_ptr, &flags, sizeof(flags)) ? -LINUX_EFAULT : 0;
}

static int darwin_rootless_storage(KernelTask *task, uint64_t address) {
    const GuestMemory *memory = task->process->memory;
    struct { uint64_t fd, label; } request;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return -LINUX_EFAULT;
    if (request.fd > INT32_MAX) return -LINUX_EBADF;
    char label[DARWIN_SANDBOX_STORAGE_LABEL_SIZE];
    int error = guest_copy_string(memory, request.label, label, sizeof(label));
    if (error) return error;
    uint32_t kind = 0;
    if (!strcmp(label, "folders")) {
        KernelProcessTable *table = kernel_cred_table(task->process);
        int unsandboxed = table && (table->records->flags & KERNEL_PID_TABLE_DARWIN_UNSANDBOXED);
        if (kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid) != 0 ||
            (!kernel_darwin_state(task->process)->storage_folders &&
             !unsandboxed &&
             !darwin_has_entitlement(task, "com.apple.rootless.storage.folders")))
            return -LINUX_EPERM;
        kind = KERNEL_STORAGE_LABEL_FOLDERS;
    } else if (*label) {
        if (strchr(label, '/')) return -LINUX_EINVAL;
        kind = KERNEL_STORAGE_LABEL_DATAVAULT;
    } else {
        return -LINUX_EOPNOTSUPP;
    }
    DarwinStorageRequest scope = {.task = task, .label = label};
    error = kernel_files_set_dir_attribute(task->process->files, (int)request.fd, KERNEL_DIR_STORAGE_LABEL, kind,
                                           label, darwin_check_storage_scope, &scope);
    if (!error) kernel_darwin_state(task->process)->pending_vault = scope.pending;
    return error;
}

static int darwin_sandbox_apply(KernelTask *task, const DarwinHost *darwin, uint64_t address) {
    const GuestMemory *memory = task->process->memory;
    DarwinSandboxApply request;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return -LINUX_EFAULT;
    if (!request.size || request.size > DARWIN_SANDBOX_PROFILE_MAX) {
        if (darwin && darwin->diag_log) darwin->diag_log("sandbox_apply_size", request.size, 0, 0);
        return -LINUX_EINVAL;
    }
    if (!!request.container != !!request.container_size || request.container_size > DARWIN_PATH_MAX) {
        if (darwin && darwin->diag_log)
            darwin->diag_log("sandbox_apply_cont", request.container, request.container_size, 0);
        return -LINUX_EINVAL;
    }
    if (request.container) {
        char container_path[DARWIN_PATH_MAX];
        if (guest_copy_in(memory, request.container, container_path, (size_t)request.container_size))
            return -LINUX_EFAULT;
    }
    KernelProcessTable *table = kernel_cred_table(task->process);
    if (table && !kernel_ptable_darwin_sandbox_schema(table))
        return kernel_ptable_install_darwin_sandbox(table, task->process->pid, NULL, (size_t)request.size);
    if (request.size > DARWIN_SANDBOX_PROFILE_MAX) {
        if (table && (table->records->flags & KERNEL_PID_TABLE_DARWIN_UNSANDBOXED))
            return kernel_ptable_install_darwin_sandbox(table, task->process->pid, NULL, (size_t)request.size);
        if (darwin && darwin->diag_log)
            darwin->diag_log("sandbox_apply_e2big", request.size, task->process->pid, 0);
        return -LINUX_E2BIG;
    }
    uint8_t *bytes = malloc((size_t)request.size);
    if (!bytes) return -LINUX_ENOMEM;
    int result = guest_copy_in(memory, request.bytecode, bytes, (size_t)request.size);
    if (!result)
        result = kernel_ptable_install_darwin_sandbox(table, task->process->pid,
                                                     bytes, (size_t)request.size);
    if (result < 0 && darwin && darwin->diag_log) {
        darwin->diag_log("sandbox_apply_err", request.size, result,
                         table ? (int64_t)table->records->flags : -1);
        if (result == -LINUX_EOPNOTSUPP) {
            DarwinSandboxProfile p;
            int d = darwin_sandbox_profile_decode(bytes, (size_t)request.size, &p);
            if (d < 0) {
                darwin->diag_log("sandbox_decode_err", d, bytes[0] | ((int64_t)bytes[1] << 8),
                                 (int64_t)bytes[6] | ((int64_t)bytes[7] << 8) | ((int64_t)bytes[8] << 16));
            } else {
                uint32_t bop = 0, bflt = 0, barg = 0;
                (void)darwin_sandbox_check_guest_profile_diag(&p, DARWIN_SANDBOX_MACOS_25A362, &bop, &bflt, &barg);
                darwin->diag_log("sandbox_why", bop, bflt, barg);
            }
        }
    }
    free(bytes);
    return result;
}

static int darwin_sandbox_builtin(KernelTask *task, const DarwinHost *darwin, uint64_t address, int install) {
    KernelProcessTable *table = kernel_cred_table(task->process);
    if (!darwin->sandbox_builtin && table &&
        (!kernel_ptable_darwin_sandbox_schema(table) || (table->records->flags & KERNEL_PID_TABLE_DARWIN_UNSANDBOXED))) {
        if (install) (void)kernel_ptable_install_darwin_sandbox(table, task->process->pid, NULL, 1);
        return 0;
    }
    if (!darwin->sandbox_builtin || !table || kernel_ptable_darwin_sandbox_schema(table) != DARWIN_SANDBOX_MACOS_25A362)
        return install ? -LINUX_EINVAL : -LINUX_ENOENT;
    struct { uint64_t name, container, container_size; } request = {0};
    const GuestMemory *memory = task->process->memory;
    size_t size = install ? sizeof(request) : sizeof(request.name);
    if (guest_copy_in(memory, address, &request, size)) return -LINUX_EFAULT;
    if (!!request.container != !!request.container_size || request.container_size > DARWIN_PATH_MAX)
        return -LINUX_EINVAL;
    if (request.container) {
        char container_path[DARWIN_PATH_MAX];
        if (guest_copy_in(memory, request.container, container_path, (size_t)request.container_size))
            return -LINUX_EFAULT;
    }
    char name[128];
    int result = guest_copy_string(memory, request.name, name, sizeof(name));
    if (result) return result;
    if (!install) return darwin->sandbox_builtin(name, NULL, NULL);
    size = DARWIN_SANDBOX_PROFILE_MAX;
    uint8_t *bytes = malloc(size);
    if (!bytes) return -LINUX_ENOMEM;
    result = darwin->sandbox_builtin(name, bytes, &size);
    if (!result) result = kernel_ptable_install_darwin_sandbox(table, task->process->pid, bytes, size);
    free(bytes);
    return result == -LINUX_ENOENT ? -LINUX_EINVAL : result;
}

int darwin_sysv_ipc(KernelTask *task, enum KernelDarwinSandboxSysVOp kind) {
    KernelProcess *process = task->process;
    int denied = kernel_ptable_darwin_sandbox_sysv(kernel_cred_table(process), process->pid, kind);
    if (denied) return denied < 0 ? denied : -LINUX_EPERM;
    // The existing IPC backend decodes Linux records. BSD callers still
    // need argument and result translation for the allowed operations.
    return -LINUX_ENOSYS;
}

typedef struct DarwinSandboxReference {
    struct DarwinSandboxReference *next;
    uint64_t handle;
    int32_t pid, version;
    int platform;
    uint8_t *bytes;
    size_t size;
} DarwinSandboxReference;

// distnoted treats a negative reference as permission to omit the check.
// Reserve a usable handle whose decision stays restrictive when we cannot retain a subject.
#define DARWIN_SANDBOX_DENIED_REFERENCE ((uint64_t)INT64_MAX)

static int darwin_sandbox_reference_authorized(KernelTask *task) {
    static const char entitlement[] = "com.apple.private.security.sandbox-reference";
    return darwin_has_entitlement(task, entitlement);
}

static DarwinSandboxReference **darwin_sandbox_reference_slot(DarwinAbiState *state, uint64_t handle) {
    DarwinSandboxReference **slot = &state->sandbox_references;
    while (*slot && (*slot)->handle != handle) slot = &(*slot)->next;
    return slot;
}

void darwin_sandbox_references_clear(DarwinAbiState *state) {
    while (state->sandbox_references) {
        DarwinSandboxReference *reference = state->sandbox_references;
        state->sandbox_references = reference->next;
        free(reference->bytes);
        free(reference);
    }
    state->sandbox_reference_count = 0;
}

static int darwin_sandbox_reference_retain(KernelTask *task, uint64_t address) {
    if (!darwin_sandbox_reference_authorized(task)) return -LINUX_EPERM;
    const GuestMemory *memory = task->process->memory;
    struct { uint64_t pid, version, output; } request;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return -LINUX_EFAULT;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    uint64_t handle = DARWIN_SANDBOX_DENIED_REFERENCE;
    DarwinSandboxReference *reference = NULL;
    if (request.pid && request.pid <= INT32_MAX && request.version && request.version <= INT32_MAX &&
        state->sandbox_reference_count < KERNEL_PID_SLOTS && state->last_sandbox_reference < handle - 1) {
        KernelProcessTable *table = kernel_cred_table(task->process);
        size_t size = 0;
        int platform = 0;
        if (!kernel_ptable_capture_darwin_sandbox(table, task->process->pid,
                (int32_t)request.pid, (uint32_t)request.version, NULL, 0, &size, &platform)) {
            reference = calloc(1, sizeof(*reference));
            if (reference) {
                reference->platform = platform;
                reference->size = size;
                if (size) {
                    reference->bytes = malloc(size);
                    if (!reference->bytes || kernel_ptable_capture_darwin_sandbox(table, task->process->pid,
                            (int32_t)request.pid, (uint32_t)request.version, reference->bytes, size, &size,
                            &reference->platform)) {
                        free(reference->bytes);
                        free(reference);
                        reference = NULL;
                    } else {
                        reference->size = size;
                    }
                }
            }
        }
        if (reference) handle = ++state->last_sandbox_reference;
    }
    int result = guest_copy_out(memory, request.output, &handle, sizeof(handle));
    if (result || !reference) {
        if (reference) free(reference->bytes);
        free(reference);
        return result;
    }
    reference->handle = handle;
    reference->pid = (int32_t)request.pid;
    reference->version = (int32_t)request.version;
    reference->next = state->sandbox_references;
    state->sandbox_references = reference;
    ++state->sandbox_reference_count;
    return 0;
}

static int darwin_sandbox_reference_release(KernelTask *task, uint64_t address) {
    if (!darwin_sandbox_reference_authorized(task)) return -LINUX_EPERM;
    uint64_t handle;
    if (guest_copy_in(task->process->memory, address, &handle, sizeof(handle))) return -LINUX_EFAULT;
    if (handle == DARWIN_SANDBOX_DENIED_REFERENCE) return 0;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinSandboxReference **slot = darwin_sandbox_reference_slot(state, handle);
    if (!*slot) return -LINUX_ESRCH;
    DarwinSandboxReference *reference = *slot;
    *slot = reference->next;
    free(reference->bytes);
    free(reference);
    --state->sandbox_reference_count;
    return 0;
}

static int darwin_sandbox_reference_check(KernelTask *task, uint64_t handle, unsigned operation,
                                           unsigned filter, const char *argument, const char *mount_path) {
    if (!darwin_sandbox_reference_authorized(task)) return -LINUX_EPERM;
    if (handle == DARWIN_SANDBOX_DENIED_REFERENCE) return 1;
    const DarwinSandboxReference *reference = *darwin_sandbox_reference_slot(kernel_darwin_state(task->process), handle);
    if (!reference) return -LINUX_ESRCH;
    int result = darwin_sandbox_query_decision(reference->bytes, reference->size,
        reference->platform ? DARWIN_SANDBOX_PLATFORM : DARWIN_SANDBOX_PLATFORM_UNKNOWN, operation, filter,
        argument, mount_path);
    if (result) return result;
    // The same sender can install a policy after connecting. A retained allowance must
    // respect its new policy and cannot authorize a different or unavailable process.
    result = kernel_ptable_check_darwin_sandbox(kernel_cred_table(task->process), task->process->pid,
        reference->pid, reference->version, operation, filter, argument, mount_path);
    return result < 0 ? 1 : result;
}

static int darwin_sandbox_check(KernelTask *task, uint64_t address) {
    const GuestMemory *memory = task->process->memory;
    DarwinSandboxQuery request;
    if (guest_copy_in(memory, address, &request, sizeof(request))) return -LINUX_EFAULT;
    int by_reference = (request.flags & DARWIN_SANDBOX_CHECK_REFERENCE) != 0;
    if (!by_reference && (!request.pid || request.pid > INT32_MAX || request.pid_version > INT32_MAX))
        return -LINUX_ESRCH;
    unsigned operation = 0;
    char argument[DARWIN_PATH_MAX] = "";
    const char *mount_path = NULL;
    if (request.operation) {
        char operation_name[64];
        int error = guest_copy_string(memory, request.operation, operation_name, sizeof(operation_name));
        if (error) return error;
        operation = darwin_sandbox_mach_operation(operation_name);
        unsigned shm_operation = darwin_sandbox_shm_operation(operation_name);
        unsigned path_operation = darwin_sandbox_path_operation(operation_name);
        unsigned service_operation = darwin_sandbox_service_operation(operation_name);
        if (service_operation) {
            operation = service_operation;
            if (!darwin_sandbox_service_filter(operation, request.filter)) return -LINUX_ENOSYS;
            if (request.filter != DARWIN_SANDBOX_NO_FILTER) {
                uint64_t address = request.argument;
                if (request.filter == DARWIN_SANDBOX_NOTIFICATION_NAME &&
                    guest_copy_in(memory, address, &address, sizeof(address))) return -LINUX_EFAULT;
                error = guest_copy_string(memory, address, argument, sizeof(argument));
                if (error) return error;
            }
        } else if (shm_operation) {
            if (request.filter != DARWIN_SANDBOX_POSIX_NAME) return -LINUX_ENOSYS;
            operation = shm_operation;
            error = guest_copy_string(memory, request.argument, argument, 256);
            if (error) return error;
        } else if (path_operation) {
            if (request.filter != DARWIN_SANDBOX_PATH || !task->process->files) return -LINUX_ENOSYS;
            operation = path_operation;
            char path[DARWIN_PATH_MAX];
            error = guest_copy_string(memory, request.argument, path, sizeof(path));
            if (error) return error;
            KernelPath resolved;
            error = kernel_path_resolve(task->process->files, KERNEL_AT_FDCWD, path, KERNEL_PATH_FOLLOW, &resolved);
            if (!error) {
                error = kernel_path_guest_name(&resolved, argument, sizeof(argument));
                if (!error) mount_path = kernel_mount_relative_path(resolved.mount, argument);
                kernel_path_release(&resolved);
            } else if (error == -LINUX_ENOENT) {
                // Allow sandbox_check on a not-yet-created leaf by resolving its parent directory.
                const char *slash = strrchr(path, '/');
                if (slash && slash[1]) {
                    char parent[DARWIN_PATH_MAX];
                    size_t plen = (slash == path) ? 1 : (size_t)(slash - path);
                    if (plen < sizeof(parent)) {
                        memcpy(parent, path, plen);
                        parent[plen] = 0;
                        if (!kernel_path_resolve(task->process->files, KERNEL_AT_FDCWD, parent,
                                                 KERNEL_PATH_FOLLOW, &resolved)) {
                            char pcanon[DARWIN_PATH_MAX];
                            if (!kernel_path_guest_name(&resolved, pcanon, sizeof(pcanon))) {
                                size_t clen = strlen(pcanon);
                                size_t llen = strlen(slash + 1);
                                int need_slash = !(clen == 1 && pcanon[0] == '/');
                                if (clen + (size_t)need_slash + llen < sizeof(argument)) {
                                    memcpy(argument, pcanon, clen);
                                    if (need_slash) argument[clen++] = '/';
                                    memcpy(argument + clen, slash + 1, llen + 1);
                                    mount_path = kernel_mount_relative_path(resolved.mount, argument);
                                    error = 0;
                                }
                            }
                            kernel_path_release(&resolved);
                        }
                    }
                }
            }
            if (error) return error;
        } else if (!operation) {
            if (!strncmp(operation_name, "iokit-", 6)) {
                uint64_t decision = 0;
                return guest_copy_out(memory, request.decision, &decision, sizeof(decision));
            }
            if (!by_reference) {
                KernelProcessTable *table = kernel_cred_table(task->process);
                int32_t version = request.flags & DARWIN_SANDBOX_CHECK_AUDIT ? (int32_t)request.pid_version : -1;
                int sandboxed = kernel_ptable_check_darwin_sandbox(table,
                    task->process->pid, (int32_t)request.pid, version, 0, 0, NULL, NULL);
                if (sandboxed < 0) return sandboxed;
                if (sandboxed == 0 || (table && (table->records->flags & KERNEL_PID_TABLE_DARWIN_UNSANDBOXED))) {
                    uint64_t decision = 0;
                    return guest_copy_out(memory, request.decision, &decision, sizeof(decision));
                }
            }
            return -LINUX_ENOSYS;
        } else if (request.filter != DARWIN_SANDBOX_NO_FILTER) {
            if (!darwin_sandbox_is_name_filter(request.filter)) return -LINUX_ENOSYS;
            error = guest_copy_string(memory, request.argument, argument, 256);
            if (error) return error;
        }
    } else if (request.filter || request.argument) {
        return -LINUX_EINVAL;
    }
    const char *name = operation ? argument : NULL;
    int result;
    if (by_reference) {
        if (request.pid) return -LINUX_EINVAL;
        result = darwin_sandbox_reference_check(task, request.pid_version, operation, (unsigned)request.filter, name, mount_path);
    } else {
        int32_t version = request.flags & DARWIN_SANDBOX_CHECK_AUDIT ? (int32_t)request.pid_version : -1;
        result = kernel_ptable_check_darwin_sandbox(kernel_cred_table(task->process), task->process->pid,
            (int32_t)request.pid, version, operation, (unsigned)request.filter, name, mount_path);
    }
    if (result < 0) return result;
    uint64_t decision = (uint64_t)result;
    return guest_copy_out(memory, request.decision, &decision, sizeof(decision));
}

static int darwin_sandbox_passthrough_access(KernelTask *task, uint64_t address) {
    enum { PASSTHROUGH_OWNED = 0x100u };
    const GuestMemory *memory = task->process->memory;
    KernelFiles *files = task->process->files;
    if (!files) return -LINUX_ENOSYS;
    struct { int64_t fd; uint64_t mode; } req;
    if (guest_copy_in(memory, address, &req, sizeof(req))) return -LINUX_EFAULT;
    if (req.fd < 0 || req.fd > INT32_MAX) return -LINUX_EBADF;
    const GuestFdResource *resource = guest_fd_get(files->table, (int)req.fd);
    if (!resource || !resource->ops || !resource->ops->stat) return -LINUX_EBADF;
    int require_owner = (req.mode & PASSTHROUGH_OWNED) != 0;
    uint64_t posix_mode = 0;
    int mode_err = darwin_translate_access_mode(task, req.mode & ~(uint64_t)PASSTHROUGH_OWNED, 1, &posix_mode);
    if (mode_err) return mode_err;
    KernelStat st = {0};
    int err = resource->ops->stat(resource->metadata, &st);
    if (err) return err;
    if (posix_mode & 2u) {
        char path[DARWIN_PATH_MAX];
        if (!kernel_files_describe_file(files, resource, path, sizeof(path))) {
            const char *rest = NULL;
            const KernelMount *mount = kernel_files_find_mount(files, path, &rest);
            if (mount && (mount->flags & KERNEL_MOUNT_READ_ONLY)) return -LINUX_EROFS;
        }
    }
    const KernelCredentials *cred = kernel_task_cred(task);
    if (require_owner && cred->euid != 0 && cred->euid != st.uid) return -LINUX_EACCES;
    int is_dir = (st.mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR;
    uint32_t rwx;
    if (cred->euid == 0) {
        rwx = 4u | 2u | ((is_dir || (st.mode & 0111u)) ? 1u : 0u);
    } else {
        uint32_t shift = (cred->euid == st.uid) ? 6u : ((cred->egid == st.gid) ? 3u : 0u);
        rwx = (st.mode >> shift) & 7u;
    }
    if (((posix_mode & 4u) && !(rwx & 4u)) ||
        ((posix_mode & 2u) && !(rwx & 2u)) ||
        ((posix_mode & 1u) && !(rwx & 1u))) {
        return -LINUX_EACCES;
    }
    return 0;
}

static int darwin_copy_out_attr_str(const GuestMemory *memory, uint64_t len_addr, uint64_t buf_addr,
                                    const char *str) {
    if (!len_addr) return 0;
    uint64_t cap = 0;
    if (guest_copy_in(memory, len_addr, &cap, sizeof(cap))) return -LINUX_EFAULT;
    if (!buf_addr || !str || !str[0]) {
        uint64_t zero = 0;
        return guest_copy_out(memory, len_addr, &zero, sizeof(zero)) ? -LINUX_EFAULT : 0;
    }
    uint64_t need = strlen(str) + 1;
    if (guest_copy_out(memory, len_addr, &need, sizeof(need))) return -LINUX_EFAULT;
    if (cap < need) return -LINUX_ERANGE;
    return guest_copy_out(memory, buf_addr, str, (size_t)need) ? -LINUX_EFAULT : 0;
}

// __mac_syscall("Quarantine", 182, &req): backing syscall for
// responsibility_get_responsible_audit_token_for_audit_token and
// responsibility_get_attribution_for_audittoken (used by tccd, ControlCenter, Spotlight, etc.).
static int darwin_responsibility_attribution(KernelTask *task, uint64_t req_addr) {
    const GuestMemory *memory = task->process->memory;
    struct {
        uint64_t pid, pidversion;
        uint64_t out_audit_token;
        uint64_t out_path_len, out_path;
        uint64_t out_binary_offset;
        uint64_t out_team_id_len, out_team_id;
        uint64_t out_signing_id_len, out_signing_id;
        uint64_t out_user_uuid;
        uint64_t out_is_platform;
        uint64_t out_entitlements_len, out_entitlements;
        uint64_t out_hosted_path_len, out_hosted_path;
        uint64_t out_persistent_id;
        uint64_t out_platform, out_sdk, out_csflags;
        uint64_t out_fsid, out_fileid;
        uint64_t out_hosted_team_len, out_hosted_team;
        uint64_t out_has_fileid;
    } req;
    if (guest_copy_in(memory, req_addr, &req, sizeof(req))) return -LINUX_EFAULT;
    if (req.pid < 1 || req.pid > INT32_MAX) return -LINUX_EINVAL;
    KernelProcessTable *table = kernel_cred_table(task->process);
    if (!table) return -LINUX_EOPNOTSUPP;
    int32_t observer = task->process->pid;
    int32_t query_pid = (int32_t)req.pid;

    KernelPidRecord qrec;
    KernelDarwinRecord qdrec;
    int error = kernel_ptable_darwin_get(table, query_pid, &qrec, &qdrec);
    if (error) return error;
    if (req.pidversion && kernel_darwin_process_version(&qrec, &qdrec) != (uint32_t)req.pidversion)
        return -LINUX_ESRCH;

    uint64_t resp_pid64 = 0, resp_identity = 0;
    error = kernel_ptable_darwin_responsibility(table, observer, query_pid, &resp_pid64, &resp_identity);
    if (error) return error;
    int32_t target_pid = (resp_pid64 >= 1 && resp_pid64 <= INT32_MAX) ? (int32_t)resp_pid64 : query_pid;

    KernelPidRecord rec = qrec;
    KernelDarwinRecord drec = qdrec;
    if (target_pid != query_pid && kernel_ptable_darwin_get(table, target_pid, &rec, &drec) != 0) {
        target_pid = query_pid;
        rec = qrec;
        drec = qdrec;
    }

    if (req.out_audit_token) {
        uint32_t token[8];
        token[0] = rec.cred.uid;
        token[1] = rec.cred.euid;
        token[2] = rec.cred.egid;
        token[3] = rec.cred.uid;
        token[4] = rec.cred.gid;
        token[5] = (uint32_t)target_pid;
        token[6] = (uint32_t)(rec.sid > 0 ? rec.sid : 100000);
        token[7] = kernel_darwin_process_version(&rec, &drec);
        if (guest_copy_out(memory, req.out_audit_token, token, sizeof(token))) return -LINUX_EFAULT;
    }

    char path[KERNEL_PID_EXE];
    path[0] = '\0';
    if (req.out_path) {
        (void)kernel_ptable_darwin_pidpath(table, observer, target_pid, path, sizeof(path));
    }
    error = darwin_copy_out_attr_str(memory, req.out_path_len, req.out_path, path);
    if (error) return error;

    uint32_t csflags = 0;
    KernelDarwinEntitlements *ent = NULL;
    int need_sig = req.out_team_id || req.out_signing_id || req.out_is_platform ||
                   req.out_csflags || req.out_persistent_id;
    if (need_sig) {
        ent = calloc(1, sizeof(*ent));
        if (!ent) return -LINUX_ENOMEM;
        if (kernel_ptable_darwin_signature(table, observer, target_pid, 0, &csflags, ent,
                                           KERNEL_DARWIN_SIGNING_METADATA) != 0) {
            csflags = 0;
            memset(ent, 0, sizeof(*ent));
        }
    }

    if (req.out_binary_offset) {
        uint64_t zero = 0;
        if (guest_copy_out(memory, req.out_binary_offset, &zero, sizeof(zero))) { free(ent); return -LINUX_EFAULT; }
    }
    error = darwin_copy_out_attr_str(memory, req.out_team_id_len, req.out_team_id, ent ? ent->team_id : "");
    if (error) { free(ent); return error; }
    error = darwin_copy_out_attr_str(memory, req.out_signing_id_len, req.out_signing_id, ent ? ent->identity : "");
    if (error) { free(ent); return error; }

    if (req.out_user_uuid) {
        if (guest_copy_out(memory, req.out_user_uuid, drec.executable_uuid, sizeof(drec.executable_uuid))) {
            free(ent); return -LINUX_EFAULT;
        }
    }
    if (req.out_is_platform) {
        uint64_t is_plat = (drec.platform_binary || (csflags & 0x04000000u)) ? 1u : 0u;
        if (guest_copy_out(memory, req.out_is_platform, &is_plat, sizeof(is_plat))) { free(ent); return -LINUX_EFAULT; }
    }
    if (req.out_entitlements_len) {
        uint64_t zero = 0;
        if (guest_copy_out(memory, req.out_entitlements_len, &zero, sizeof(zero))) { free(ent); return -LINUX_EFAULT; }
    }
    error = darwin_copy_out_attr_str(memory, req.out_hosted_path_len, req.out_hosted_path, "");
    if (error) { free(ent); return error; }
    if (req.out_persistent_id) {
        uint8_t pid_buf[32] = {0};
        if (ent && ent->has_cdhash) memcpy(pid_buf, ent->cdhash, sizeof(ent->cdhash));
        if (guest_copy_out(memory, req.out_persistent_id, pid_buf, sizeof(pid_buf))) { free(ent); return -LINUX_EFAULT; }
    }
    if (req.out_platform) {
        uint32_t plat = drec.build_platform ? drec.build_platform : 1u; // PLATFORM_MACOS
        if (guest_copy_out(memory, req.out_platform, &plat, sizeof(plat))) { free(ent); return -LINUX_EFAULT; }
    }
    if (req.out_sdk) {
        uint32_t sdk = 0x001a0000u; // macOS 26.0
        if (guest_copy_out(memory, req.out_sdk, &sdk, sizeof(sdk))) { free(ent); return -LINUX_EFAULT; }
    }
    if (req.out_csflags) {
        uint64_t flags64 = csflags;
        if (guest_copy_out(memory, req.out_csflags, &flags64, sizeof(flags64))) { free(ent); return -LINUX_EFAULT; }
    }
    if (req.out_fsid) {
        uint32_t zero = 0;
        if (guest_copy_out(memory, req.out_fsid, &zero, sizeof(zero))) { free(ent); return -LINUX_EFAULT; }
    }
    if (req.out_fileid) {
        uint64_t zero = 0;
        if (guest_copy_out(memory, req.out_fileid, &zero, sizeof(zero))) { free(ent); return -LINUX_EFAULT; }
    }
    error = darwin_copy_out_attr_str(memory, req.out_hosted_team_len, req.out_hosted_team, "");
    if (error) { free(ent); return error; }
    if (req.out_has_fileid) {
        uint8_t zero = 0;
        if (guest_copy_out(memory, req.out_has_fileid, &zero, sizeof(zero))) { free(ent); return -LINUX_EFAULT; }
    }
    free(ent);
    return 0;
}

int darwin_mac_syscall(KernelTask *task, const DarwinHost *darwin,
                              const uint64_t args[8]) {
    enum { RESPONSIBILITY_GET = 180, RESPONSIBILITY_GET_ATTRIBUTION = 182 };
    const GuestMemory *memory = task->process->memory;
    char policy[128];
    int error = guest_copy_string(memory, args[0], policy, sizeof(policy));
    if (error) return error;
    if (!strcmp(policy, "Sandbox")) {
        int sres;
        switch (args[1]) {
        case DARWIN_SANDBOX_APPLY_PROFILE: sres = darwin_sandbox_apply(task, darwin, args[2]); break;
        case DARWIN_SANDBOX_APPLY_BUILTIN: case DARWIN_SANDBOX_QUERY_BUILTIN:
            sres = darwin_sandbox_builtin(task, darwin, args[2], args[1] == DARWIN_SANDBOX_APPLY_BUILTIN); break;
        case DARWIN_SANDBOX_CHECK: sres = darwin_sandbox_check(task, args[2]); break;
        case DARWIN_SANDBOX_REFERENCE_RETAIN: sres = darwin_sandbox_reference_retain(task, args[2]); break;
        case DARWIN_SANDBOX_REFERENCE_RELEASE: sres = darwin_sandbox_reference_release(task, args[2]); break;
        case DARWIN_SANDBOX_SANDCASTLE_PATTERN_SET: {
            struct { uint64_t kind, address, size; } req;
            if (guest_copy_in(memory, args[2], &req, sizeof(req)) ||
                (req.size && guest_memory_prefix(memory, (GuestAddress){req.address}, req.size, GUEST_READ) != req.size))
                sres = -LINUX_EFAULT;
            else sres = 0;
            break;
        }
        case DARWIN_SANDBOX_EXTENSION_ISSUE: case DARWIN_SANDBOX_EXTENSION_CONSUME:
        case DARWIN_SANDBOX_EXTENSION_RELEASE: sres = darwin_container_extension(task, darwin, args[1], args[2]); break;
        case DARWIN_SANDBOX_PASSTHROUGH_ACCESS: sres = darwin_sandbox_passthrough_access(task, args[2]); break;
        case DARWIN_SANDBOX_REGISTER_APP_CONTAINER: sres = darwin_register_app_container(task, args[2]); break;
        case DARWIN_SANDBOX_CHECK_APP_CONTAINER: sres = darwin_check_app_container(task, args[2]); break;
        case DARWIN_SANDBOX_SET_STORAGE_LABEL: sres = darwin_rootless_storage(task, args[2]); break;
        default: sres = -LINUX_ENOSYS; break;
        }
        if (darwin && darwin->trace_stderr && darwin->service_trace_enabled &&
            darwin->service_trace_enabled()) {
            char sb[96];
            int sn = snprintf(sb, sizeof(sb), "vmia darwin-sandbox call=%llu ret=%d\n",
                              (unsigned long long)args[1], sres);
            if (sn > 0) darwin->trace_stderr(sb, (size_t)sn);
        }
        return sres;
    }
    if (!strcmp(policy, "AMFI") && args[1] == 90) {
        struct { uint64_t input_flags, output_ptr; } req;
        if (guest_copy_in(memory, args[2], &req, sizeof(req))) return -LINUX_EFAULT;
        if (!req.output_ptr) return -LINUX_EINVAL;
        uint64_t out_flags = 0x1ff;
        return guest_copy_out(memory, req.output_ptr, &out_flags, sizeof(out_flags)) ? -LINUX_EFAULT : 0;
    }
    if (!strcmp(policy, "AMFI") && args[1] == 102) return 0; // LWCR constraint validation
    if (!strcmp(policy, "Quarantine") && (args[1] == 84 || args[1] == 87 || args[1] == 181)) return 0;
    if (!strcmp(policy, "Quarantine") && args[1] == RESPONSIBILITY_GET_ATTRIBUTION)
        return darwin_responsibility_attribution(task, args[2]);
    if (strcmp(policy, "Quarantine") || args[1] != RESPONSIBILITY_GET) return -LINUX_ENOSYS;
    struct { int64_t pid; uint64_t out_pid, out_identity, reserved[2]; } query;
    if (guest_copy_in(memory, args[2], &query, sizeof(query))) return -LINUX_EFAULT;
    if (query.pid < 1 || query.pid > INT32_MAX || query.reserved[0] || query.reserved[1]) return -LINUX_EINVAL;
    uint64_t pid, identity;
    error = kernel_ptable_darwin_responsibility(kernel_cred_table(task->process), task->process->pid,
                                                (int32_t)query.pid, &pid, &identity);
    if (error) return error;
    if (query.out_pid && guest_copy_out(memory, query.out_pid, &pid, sizeof(pid))) return -LINUX_EFAULT;
    return query.out_identity ? guest_copy_out(memory, query.out_identity, &identity, sizeof(identity)) : 0;
}

int64_t darwin_spawn(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    const GuestMemory *memory = task->process->memory;
    if (!darwin->spawn) return -LINUX_ENOSYS;
    if (args[0] && guest_memory_prefix(memory, (GuestAddress){args[0]}, sizeof(int32_t), GUEST_WRITE) != sizeof(int32_t))
        return -LINUX_EFAULT;
    enum { ATTRIBUTE, FILE_ACTIONS, PORT_ACTIONS, MAC_EXTENSIONS, COALITIONS,
           PERSONA, POSIX_CREDENTIALS, SUBSYSTEM_ROOT, CONCLAVE, SPAWN_DESC_FIELDS };
    struct { uint64_t size, address; } descriptor[SPAWN_DESC_FIELDS] = {0};
    if (args[2] && guest_copy_in(memory, args[2], descriptor, sizeof(descriptor))) return -LINUX_EFAULT;
    if (descriptor[SUBSYSTEM_ROOT].size || descriptor[SUBSYSTEM_ROOT].address)
        return -LINUX_EOPNOTSUPP;
    // XNU consumes the conclave ID only when Exclaves are available. A VMIA guest
    // has no Exclaves, so continue with the ordinary spawn without importing the ID.

    DarwinSpawnRequest request = {.exec = {args[1], args[3], args[4]}};
    if (descriptor[PERSONA].size || descriptor[PERSONA].address) {
        struct { uint32_t id, flags, uid, gid, ngroups, groups[16], gmuid; } persona = {0};
        if (descriptor[PERSONA].size < 20 || descriptor[PERSONA].size > sizeof(persona)) return -LINUX_EINVAL;
        if (guest_copy_in(memory, descriptor[PERSONA].address, &persona, (size_t)descriptor[PERSONA].size))
            return -LINUX_EFAULT;
        if (persona.flags & 0x10000u) { request.set_uid = 1; request.uid = persona.uid; }
        if (persona.flags & 0x20000u) { request.set_gid = 1; request.gid = persona.gid; }
        if (persona.flags & 0x40000u) {
            if (persona.ngroups > 16) return -LINUX_EINVAL;
            request.set_groups = 1;
            request.ngroups = persona.ngroups;
            memcpy(request.groups, persona.groups, persona.ngroups * sizeof(uint32_t));
        }
    }
    if (descriptor[POSIX_CREDENTIALS].size || descriptor[POSIX_CREDENTIALS].address) {
        struct { uint32_t flags, uid, gid, ngroups, groups[16], gmuid; char login[256]; } pcred = {0};
        if (descriptor[POSIX_CREDENTIALS].size < 16 || descriptor[POSIX_CREDENTIALS].size > sizeof(pcred))
            return -LINUX_EINVAL;
        if (guest_copy_in(memory, descriptor[POSIX_CREDENTIALS].address, &pcred,
                          (size_t)descriptor[POSIX_CREDENTIALS].size))
            return -LINUX_EFAULT;
        if (pcred.flags & 0x10000u) { request.set_uid = 1; request.uid = pcred.uid; }
        if (pcred.flags & 0x20000u) { request.set_gid = 1; request.gid = pcred.gid; }
        if (pcred.flags & 0x40000u) {
            if (pcred.ngroups > 16) return -LINUX_EINVAL;
            request.set_groups = 1;
            request.ngroups = pcred.ngroups;
            memcpy(request.groups, pcred.groups, pcred.ngroups * sizeof(uint32_t));
        }
        if (pcred.flags & 0x100000u) {
            request.set_login = 1;
            memcpy(request.login, pcred.login, sizeof(request.login) - 1);
            request.login[sizeof(request.login) - 1] = '\0';
        }
    }
    if (descriptor[MAC_EXTENSIONS].size || descriptor[MAC_EXTENSIONS].address) {
        int error = darwin_spawn_mac(memory, descriptor[MAC_EXTENSIONS].address, descriptor[MAC_EXTENSIONS].size,
                                     &request);
        if (error) return error;
    }
    if (descriptor[COALITIONS].size) {
        struct { uint64_t id; uint32_t role, reserved1; uint64_t reserved2; } membership[KERNEL_DARWIN_COALITION_TYPES];
        if (descriptor[COALITIONS].size != sizeof(membership)) return -LINUX_EINVAL;
        if (guest_copy_in(memory, descriptor[COALITIONS].address, membership, sizeof(membership))) return -LINUX_EFAULT;
        for (unsigned i = 0; i < KERNEL_DARWIN_COALITION_TYPES; ++i) {
            if (membership[i].reserved1 || membership[i].reserved2) return -LINUX_EINVAL;
            request.coalitions.id[i] = membership[i].id;
            request.coalitions.role[i] = membership[i].role;
        }
    }
    if (descriptor[ATTRIBUTE].size) {
        struct { uint16_t flags, pad; uint32_t defaults, mask; int32_t pgroup; } attribute = {0};
        if (descriptor[ATTRIBUTE].size < 12) return -LINUX_EINVAL;
        size_t copy_sz = descriptor[ATTRIBUTE].size < sizeof(attribute) ? descriptor[ATTRIBUTE].size : sizeof(attribute);
        if (guest_copy_in(memory, descriptor[ATTRIBUTE].address, &attribute, copy_sz))
            return -LINUX_EFAULT;
        const uint16_t supported = DARWIN_SPAWN_SETPGROUP | DARWIN_SPAWN_DEFAULT_SIGNALS |
                                   DARWIN_SPAWN_SIGNAL_MASK | DARWIN_SPAWN_SETEXEC | DARWIN_SPAWN_CLOEXEC_DEFAULT |
                                   0x0100 | 0x0200 | 0x0400 | 0x0800;
        if (attribute.flags & ~supported) return -LINUX_EOPNOTSUPP;
        request.flags = attribute.flags;
        request.set_exec = (attribute.flags & DARWIN_SPAWN_SETEXEC) != 0;
        request.default_signals = attribute.defaults;
        request.signal_mask = attribute.mask;
        request.pgroup = attribute.pgroup;
    }
    if (request.set_exec && (request.coalitions.id[0] || request.coalitions.id[1]))
        return -LINUX_EOPNOTSUPP;
    if (!request.set_exec) {
        int error = kernel_ptable_darwin_sandbox_fork(kernel_cred_table(task->process), task->process->pid);
        if (error) return error;
    }
    uint32_t watchports[DARWIN_SPAWN_PORT_ACTION_MAX], watchport_count = 0;
    if (descriptor[PORT_ACTIONS].size || descriptor[PORT_ACTIONS].address) {
        kernel_darwin_abi_lock(task->process);
        int error = darwin_spawn_ports(task, descriptor[PORT_ACTIONS].address, descriptor[PORT_ACTIONS].size,
                                       &request, watchports, &watchport_count);
        kernel_darwin_abi_unlock(task->process);
        if (error) return error;
    }

    if (descriptor[FILE_ACTIONS].size) {
        struct { uint32_t allocated, count; } header;
        uint64_t address = descriptor[FILE_ACTIONS].address;
        if (descriptor[FILE_ACTIONS].size < sizeof(header)) return -LINUX_EINVAL;
        if (guest_copy_in(memory, address, &header, sizeof(header))) return -LINUX_EFAULT;
        /* Each action holds a path: the bound is the Darwin guest's descriptor limit (4096,
           host/darwin/darwin_guest.c), not the table's, which would let a request allocate a
           gigabyte. */
        if (header.count > header.allocated || header.count > 4096 ||
            descriptor[FILE_ACTIONS].size != sizeof(header) + (uint64_t)header.count * sizeof(*request.files))
            return -LINUX_EINVAL;
        if (header.count) {
            const size_t bytes = (size_t)header.count * sizeof(*request.files);
            request.files = malloc(bytes);
            if (!request.files) return -LINUX_ENOMEM;
            if (guest_copy_in(memory, address + sizeof(header), request.files, bytes)) {
                free(request.files);
                return -LINUX_EFAULT;
            }
        }
        request.file_count = header.count;
        for (uint32_t i = 0; i < request.file_count; ++i) {
            const DarwinSpawnFileAction *action = &request.files[i];
            if (action->type < DARWIN_SPAWN_OPEN ||
                (action->type > DARWIN_SPAWN_INHERIT && action->type != DARWIN_SPAWN_CHDIR &&
                 action->type != DARWIN_SPAWN_FCHDIR) ||
                (action->type == DARWIN_SPAWN_OPEN && !memchr(action->path, 0, sizeof(action->path))) ||
                (action->type == DARWIN_SPAWN_CHDIR && !memchr(action->directory, 0, sizeof(action->directory)))) {
                free(request.files);
                return -LINUX_EOPNOTSUPP;
            }
        }
    }
    int64_t result = darwin->spawn(task, &request);
    free(request.files);
    if (result <= 0) return result;
    int32_t pid = (int32_t)result;
    darwin_spawn_attach_watchports(task, pid, watchports, watchport_count);
    return args[0] ? guest_copy_out(memory, args[0], &pid, sizeof(pid)) : 0;
}

int darwin_sigaction(KernelTask *task, const uint64_t args[8]) {
    const GuestMemory *memory = task->process->memory;
    int signum = (int)(int32_t)args[0];
    if (signum < 1 || signum >= 32) return -LINUX_EINVAL;
    uint64_t linux_mask = kernel_darwin_signal_mask(UINT64_C(1) << (unsigned)(signum - 1), 0);
    if (!linux_mask) return -LINUX_EINVAL;
    int linux_sig = __builtin_ctzll(linux_mask) + 1;
    if (args[1] && (linux_sig == KERNEL_SIGKILL || linux_sig == KERNEL_SIGSTOP)) return -LINUX_EINVAL;
    enum {
        D_SA_ONSTACK = 0x0001, D_SA_RESTART = 0x0002, D_SA_RESETHAND = 0x0004,
        D_SA_NOCLDSTOP = 0x0008, D_SA_NODEFER = 0x0010, D_SA_NOCLDWAIT = 0x0020, D_SA_SIGINFO = 0x0040,
        L_SA_NOCLDSTOP = 0x00000001u, L_SA_NOCLDWAIT = 0x00000002u, L_SA_SIGINFO = 0x00000004u,
        L_SA_ONSTACK = 0x08000000u, L_SA_RESTART = 0x10000000u, L_SA_NODEFER = 0x40000000u,
        L_SA_RESETHAND = 0x80000000u,
    };
    struct { uint64_t handler, tramp; uint32_t mask; int32_t flags; } nsa = {0};
    if (args[1] && guest_copy_in(memory, args[1], &nsa, sizeof(nsa))) return -LINUX_EFAULT;
    if (args[2]) {
        const LinuxSigAction *cur = kernel_signal_action(task->process, linux_sig);
        uint32_t dflags = 0;
        if (cur->flags & L_SA_ONSTACK) dflags |= D_SA_ONSTACK;
        if (cur->flags & L_SA_RESTART) dflags |= D_SA_RESTART;
        if (cur->flags & L_SA_RESETHAND) dflags |= D_SA_RESETHAND;
        if (cur->flags & L_SA_NOCLDSTOP) dflags |= D_SA_NOCLDSTOP;
        if (cur->flags & L_SA_NODEFER) dflags |= D_SA_NODEFER;
        if (cur->flags & L_SA_NOCLDWAIT) dflags |= D_SA_NOCLDWAIT;
        if (cur->flags & L_SA_SIGINFO) dflags |= D_SA_SIGINFO;
        struct { uint64_t handler; uint32_t mask; int32_t flags; } osa = {
            .handler = cur->handler,
            .mask = (uint32_t)kernel_darwin_signal_mask(cur->mask, 1),
            .flags = (int32_t)dflags,
        };
        if (guest_copy_out(memory, args[2], &osa, sizeof(osa))) return -LINUX_EFAULT;
    }
    if (args[1]) {
        uint64_t lflags = 0;
        if (nsa.flags & D_SA_ONSTACK) lflags |= L_SA_ONSTACK;
        if (nsa.flags & D_SA_RESTART) lflags |= L_SA_RESTART;
        if (nsa.flags & D_SA_RESETHAND) lflags |= L_SA_RESETHAND;
        if (nsa.flags & D_SA_NOCLDSTOP) lflags |= L_SA_NOCLDSTOP;
        if (nsa.flags & D_SA_NODEFER) lflags |= L_SA_NODEFER;
        if (nsa.flags & D_SA_NOCLDWAIT) lflags |= L_SA_NOCLDWAIT;
        if (nsa.flags & D_SA_SIGINFO) lflags |= L_SA_SIGINFO;
        LinuxSigAction update = {
            .handler = nsa.handler,
            .flags = lflags,
            .restorer = nsa.tramp,
            .mask = kernel_darwin_signal_mask(nsa.mask, 0),
        };
        return kernel_signal_set_action(task->process, linux_sig, update);
    }
    return 0;
}

int darwin_sigprocmask(KernelTask *task, const uint64_t args[8]) {
    enum { BLOCK = 1, UNBLOCK = 2, SET_MASK = 3 };
    const GuestMemory *memory = task->process->memory;
    uint32_t next = 0;
    if (args[1]) {
        if (args[0] < BLOCK || args[0] > SET_MASK) return -LINUX_EINVAL;
        if (guest_copy_in(memory, args[1], &next, sizeof(next))) return -LINUX_EFAULT;
    }
    uint64_t previous = task->signal_mask;
    uint32_t old = (uint32_t)kernel_darwin_signal_mask(previous, 1);
    if (args[2] && guest_copy_out(memory, args[2], &old, sizeof(old))) return -LINUX_EFAULT;
    if (args[1]) {
        uint64_t mask = kernel_darwin_signal_mask(next, 0);
        if (args[0] == BLOCK) mask |= previous;
        if (args[0] == UNBLOCK) mask = previous & ~mask;
        kernel_signal_swap_mask(task, mask);
    }
    return 0;
}




static int darwin_fileport_slot_alloc(Instance *instance, const char *path, uint32_t open_flags,
                                      uint32_t *out_idx, uint32_t *out_seq) {
    KernelDarwinShared *shared = kernel_darwin_shared(instance);
    KernelDarwinFileports *fps = shared ? &shared->fileports : NULL;
    if (!fps || !instance->processes) return -LINUX_EOPNOTSUPP;
    kernel_ptable_lock_word(instance->processes, &fps->lock);
    int reuse = -1, free_idx = -1;
    for (int i = 0; i < (int)KERNEL_DARWIN_FILEPORTS; ++i) {
        if (fps->slots[i].seq && kernel_object_valid(fps->slots[i].object) &&
            !kernel_object_live(instance->objects, fps->slots[i].object)) {
            fps->slots[i].seq = 0;
            fps->slots[i].object = (KernelObjectId){0};
        }
        if (!fps->slots[i].seq) {
            if (free_idx < 0) free_idx = i;
        } else if (fps->slots[i].open_flags == open_flags && !strcmp(fps->slots[i].path, path)) {
            reuse = i;
            break;
        }
    }
    int err = 0;
    if (reuse >= 0) {
        *out_idx = (uint32_t)reuse;
        *out_seq = fps->slots[reuse].seq;
    } else if (free_idx >= 0) {
        size_t len = strlen(path);
        if (len >= sizeof(fps->slots[free_idx].path)) {
            err = -LINUX_ENAMETOOLONG;
        } else {
            uint32_t seq = ++fps->next_seq;
            if (!seq) seq = ++fps->next_seq;
            fps->slots[free_idx].seq = seq;
            fps->slots[free_idx].open_flags = open_flags;
            fps->slots[free_idx].object = (KernelObjectId){0};
            memcpy(fps->slots[free_idx].path, path, len + 1);
            *out_idx = (uint32_t)free_idx;
            *out_seq = seq;
        }
    } else {
        err = -LINUX_ENOSPC;
    }
    kernel_ptable_unlock_word(&fps->lock);
    return err;
}

int64_t darwin_fileport_makeport(KernelTask *task, const uint64_t args[8]) {
    Instance *instance = task->process->instance;
    if (!instance || !instance->objects || !task->process->files) return -LINUX_EOPNOTSUPP;
    int fd = (int)args[0];
    uint64_t out_addr = args[1];
    if (!out_addr) return -LINUX_EFAULT;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    int relock = kernel_darwin_thread(task)->abi_lock_held && state->abi_lock_ready;
    if (relock) kernel_darwin_abi_unlock(task->process);

    GuestFileDescription *desc = guest_fd_acquire(task->process->files->table, fd);
    if (!desc) {
        if (relock) kernel_darwin_abi_lock(task->process);
        return -LINUX_EBADF;
    }
    const GuestFdResource *resource = guest_file_resource(desc);
    KernelObjectKey key = {.kind = KERNEL_OBJECT_BACKED_PORT};
    int err = 0;
    uint32_t ref = 0, slot_idx = 0, slot_seq = 0;
    int has_slot = 0;
    unsigned flags = 0;
    KernelObjectId desc_id = {0};
    int64_t native = instance->unix_host_handle ? instance->unix_host_handle(resource)
                   : resource->kind == GUEST_FILE_NATIVE ? (int64_t)resource->handle : -1;
    if (kernel_unix_file(resource, &ref, &flags) && instance->unix_sockets) {
        key.key[0] = (uint64_t)ref | ((uint64_t)flags << 32);
        key.key[1] = 1u; // UNIX socket endpoint
    } else if (native >= 0 && instance->hold_handle && instance->open_handle) {
        int64_t hold = 0;
        int open_flags = resource->ops && resource->ops->get_flags ? resource->ops->get_flags(resource->metadata) : KOPEN_RDWR;
        err = instance->hold_handle(instance, native, &hold);
        if (!err) {
            key.key[0] = (uint64_t)hold;
            key.key[1] = 2u | ((uint64_t)(open_flags < 0 ? KOPEN_RDWR : (unsigned)open_flags) << 32);
        }
    } else if (kernel_event_file_id(resource, &desc_id)) {
        key.key[0] = ((uint64_t)desc_id.generation << 32) | desc_id.index;
        key.key[1] = 4u; // eventfd / timerfd
    } else if (kernel_shared_fifo_file_id(resource, &desc_id)) {
        key.key[0] = ((uint64_t)desc_id.generation << 32) | desc_id.index;
        key.key[1] = 5u; // instance pipe / FIFO end
    } else if ((err = kernel_tmpfs_share_file(resource, NULL, 0, &desc_id)) > 0) {
        err = 0;
        key.key[0] = ((uint64_t)desc_id.generation << 32) | desc_id.index;
        key.key[1] = 6u; // tmpfs description
    } else if (!err) {
        char fpath[KERNEL_DARWIN_FILEPORT_PATH];
        unsigned held = task->locks_held;
        kernel_lock_acquire(task, KSYS_LOCK_FD);
        err = kernel_files_describe_file(task->process->files, resource, fpath, sizeof(fpath));
        kernel_lock_narrow(task, held);
        if (err) {
            err = -LINUX_EOPNOTSUPP;
        } else {
            int open_flags = resource->ops && resource->ops->get_flags ? resource->ops->get_flags(resource->metadata)
                                                                       : KOPEN_RDONLY;
            uint32_t sanitized = (uint32_t)(open_flags < 0 ? KOPEN_RDONLY : open_flags) &
                                 (uint32_t)(KOPEN_ACCMODE | KOPEN_DIRECTORY | KOPEN_NONBLOCK | KOPEN_PATH);
            err = darwin_fileport_slot_alloc(instance, fpath, sanitized, &slot_idx, &slot_seq);
            if (!err) {
                has_slot = 1;
                key.key[0] = ((uint64_t)slot_seq << 32) | slot_idx;
                key.key[1] = 7u;
            }
        }
    }
    guest_file_release(desc);
    if (err) {
        if (relock) kernel_darwin_abi_lock(task->process);
        return err;
    }

    KernelObjectId id = {0};
    err = kernel_object_get(instance->objects, &key, &id);
    if (!err) err = kernel_object_backing_reference(instance->objects, id);
    if (!err) kernel_object_put(instance->objects, id);
    if (has_slot && kernel_darwin_shared(instance)) {
        KernelDarwinFileports *fps = &kernel_darwin_shared(instance)->fileports;
        kernel_ptable_lock_word(instance->processes, &fps->lock);
        if (fps->slots[slot_idx].seq == slot_seq) {
            if (err) {
                fps->slots[slot_idx].seq = 0;
                fps->slots[slot_idx].object = (KernelObjectId){0};
            } else {
                fps->slots[slot_idx].object = id;
            }
        }
        kernel_ptable_unlock_word(&fps->lock);
    }
    if (err) {
        if (kernel_object_valid(id)) kernel_object_put(instance->objects, id);
        if (((key.key[1] & 0xffffffffu) == 2u || (key.key[1] & 0xffffffffu) == 3u) && instance->release_handle)
            instance->release_handle(instance, (int64_t)key.key[0]);
        if (relock) kernel_darwin_abi_lock(task->process);
        return err;
    }

    if (relock) kernel_darwin_abi_lock(task->process);
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    if (!name) {
        kernel_object_receipt_drop(instance->objects, id);
        return -LINUX_ENOMEM;
    }
    DarwinPort *port = darwin_port(state, name);
    darwin_port_set_kind(state, port, DARWIN_PORT_FILEPORT);
    port->object = id;
    port->send_refs = 1;
    state->memory_instance = instance;
    if (guest_copy_out(task->process->memory, out_addr, &name, sizeof(name))) {
        darwin_object_port_drop(state, port);
        return -LINUX_EFAULT;
    }
    return 0;
}

int64_t darwin_fileport_makefd(KernelTask *task, const uint64_t args[8]) {
    Instance *instance = task->process->instance;
    if (!instance || !instance->objects || !task->process->files) return -LINUX_EOPNOTSUPP;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinPort *port = darwin_port(state, (uint32_t)args[0]);
    if (!port || port->kind != DARWIN_PORT_FILEPORT || !port->send_refs) return -LINUX_EINVAL;
    KernelObjectKey key;
    if (kernel_object_key(instance->objects, port->object, &key) || key.kind != KERNEL_OBJECT_BACKED_PORT)
        return -LINUX_EINVAL;

    int relock = kernel_darwin_thread(task)->abi_lock_held && state->abi_lock_ready;
    if (relock) kernel_darwin_abi_unlock(task->process);

    uint32_t subkind = (uint32_t)key.key[1];
    GuestFdResource adopted = {0};
    int64_t result = -LINUX_EOPNOTSUPP;
    if (subkind == 1u && instance->unix_sockets) {
        uint32_t ref = (uint32_t)key.key[0];
        unsigned open_flags = (unsigned)(key.key[0] >> 32);
        int err = kernel_unix_hold(instance->unix_sockets, ref, instance->processes->self);
        if (err) {
            result = err;
        } else {
            err = kernel_unix_file_adopt(instance->unix_sockets, ref, open_flags, &adopted);
            if (err) {
                kernel_unix_drop(instance->unix_sockets, ref, instance->processes->self);
                result = err;
            } else {
                result = guest_fd_add(task->process->files->table, adopted, 0);
            }
        }
    } else if (subkind == 2u && instance->fetch_handle && instance->open_handle) {
        int64_t native = -1;
        unsigned open_flags = (unsigned)(key.key[1] >> 32);
        int err = instance->fetch_handle(instance, (int64_t)key.key[0], 0, &native);
        if (!err) err = instance->open_handle(instance, native, open_flags, &adopted);
        result = err ? err : guest_fd_add(task->process->files->table, adopted, 0);
    } else if ((subkind == 4u || subkind == 5u) && instance->description_files) {
        KernelObjectId obj = {.index = (uint32_t)key.key[0], .generation = (uint32_t)(key.key[0] >> 32)};
        guest_description_adopt_lock(instance->description_files);
        GuestFileDescription *wrapper = guest_description_find(instance->description_files, obj.index);
        if (wrapper) {
            result = guest_fd_add_file(task->process->files->table, wrapper, 0);
            if (result >= 0) kernel_object_right_installed(instance->objects, obj);
        } else {
            int err = kernel_object_hold(instance->objects, obj, instance->objects->processes->self, 0);
            if (err) {
                result = err;
            } else {
                err = subkind == 4u
                          ? kernel_event_file_adopt(instance, task->process->files->table->epolls, obj, &adopted)
                          : kernel_shared_fifo_adopt(instance, obj, &adopted);
                if (err) {
                    kernel_object_put(instance->objects, obj);
                    result = err;
                } else {
                    result = guest_fd_add(task->process->files->table, adopted, 0);
                    if (result >= 0) kernel_object_right_installed(instance->objects, obj);
                }
            }
        }
        guest_description_adopt_unlock(instance->description_files);
    } else if (subkind == 6u && instance->description_files) {
        KernelObjectId obj = {.index = (uint32_t)key.key[0], .generation = (uint32_t)(key.key[0] >> 32)};
        guest_description_adopt_lock(instance->description_files);
        result = kernel_tmpfs_install_right(instance, task->process->files->table, obj, 0);
        guest_description_adopt_unlock(instance->description_files);
    } else if (subkind == 7u && kernel_darwin_shared(instance) && instance->processes) {
        KernelDarwinFileports *fps = &kernel_darwin_shared(instance)->fileports;
        uint32_t idx = (uint32_t)key.key[0];
        uint32_t seq = (uint32_t)(key.key[0] >> 32);
        char path[KERNEL_DARWIN_FILEPORT_PATH];
        uint32_t open_flags = KOPEN_RDONLY;
        int valid = 0;
        if (idx < KERNEL_DARWIN_FILEPORTS) {
            kernel_ptable_lock_word(instance->processes, &fps->lock);
            if (fps->slots[idx].seq == seq && fps->slots[idx].path[0]) {
                size_t len = strlen(fps->slots[idx].path);
                if (len < sizeof(path)) {
                    open_flags = fps->slots[idx].open_flags;
                    memcpy(path, fps->slots[idx].path, len + 1);
                    valid = 1;
                }
            }
            kernel_ptable_unlock_word(&fps->lock);
        }
        if (!valid) {
            result = -LINUX_ESTALE;
        } else {
            GuestFileDescription *opened = NULL;
            unsigned held = task->locks_held;
            kernel_lock_acquire(task, KSYS_LOCK_FD);
            int err = kernel_files_open(task->process->files, path, open_flags, &opened);
            kernel_lock_narrow(task, held);
            if (err) {
                result = err;
            } else {
                result = guest_fd_add_file(task->process->files->table, opened, 0);
            }
        }
    }

    if (relock) kernel_darwin_abi_lock(task->process);
    return result;
}
