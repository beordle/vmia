#include "core/snapshot/snapshot.h"
#include "personality/darwin/syscall.h"
#include "abi/darwin/signal.h"
#include "abi/guest_abi.h"
#include "core/task/signal.h"
#include "personality/darwin/internal.h"
#include "abi/darwin/codesign.h"
#include "abi/darwin/iokit.h"
#include "abi/darwin/macho.h"
#include "abi/darwin/sandbox.h"
#include "core/audio/dsp.h"
#include "personality/darwin/cfprefsd.h"
#include "personality/darwin/configd.h"
#include "personality/darwin/devices.h"
#include "personality/darwin/dnssd.h"
#include "personality/darwin/libinfo.h"
#include "personality/darwin/lsd.h"
#include "personality/darwin/pasteboard.h"
#include "personality/darwin/trustd.h"
#include "personality/darwin/windowserver.h"
#include "personality/darwin/xpc_launch.h"
#include "personality/darwin/mdns.h"
#include "personality/darwin/necp.h"
#include "personality/darwin/surface.h"
#include "personality/darwin/workqueue.h"
#include "personality/darwin/xpc.h"
#include "personality/darwin/shared.h"
#include "core/linux_errno.h"
#include "core/event/epoll.h"
#include "core/event/waiter.h"
#include "core/event/futex.h"
#include "core/event/shared_pipe.h"
#include "core/fd/sys_file.h"
#include "core/fs/overlayfs.h"
#include "core/fs/dcache.h"
#include "core/fs/tmpfs.h"
#include "core/host_memory.h"
#include "core/snapshot/session_coord.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/mm/mm.h"
#include "core/net/identity.h"
#include "core/net/socket.h"
#include "core/net/unix_socket.h"
#include "core/task/clock.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Darwin BSD syscall numbers and errors differ from the Linux ABI. This subset uses the same
// VMIA descriptors and task operations as Linux.
int darwin_abi_errno(int error) {
    switch (error) {
    case LINUX_EDEADLK: return 11;
    case LINUX_EAGAIN: return 35;
    case LINUX_EINPROGRESS: return 36;
    case LINUX_EALREADY: return 37;
    case LINUX_ENOTSOCK: return 38;
    case LINUX_EDESTADDRREQ: return 39;
    case LINUX_EMSGSIZE: return 40;
    case LINUX_EPROTOTYPE: return 41;
    case LINUX_ENOPROTOOPT: return 42;
    case LINUX_EPROTONOSUPPORT: return 43;
    case LINUX_ESOCKTNOSUPPORT: return 44;
    case LINUX_EOPNOTSUPP: return 45;
    case LINUX_EPFNOSUPPORT: return 46;
    case LINUX_EAFNOSUPPORT: return 47;
    case LINUX_EADDRINUSE: return 48;
    case LINUX_EADDRNOTAVAIL: return 49;
    case LINUX_ENETDOWN: return 50;
    case LINUX_ENETUNREACH: return 51;
    case LINUX_ENETRESET: return 52;
    case LINUX_ECONNABORTED: return 53;
    case LINUX_ECONNRESET: return 54;
    case LINUX_ENOBUFS: return 55;
    case LINUX_EISCONN: return 56;
    case LINUX_ENOTCONN: return 57;
    case LINUX_ESHUTDOWN: return 58;
    case LINUX_ETOOMANYREFS: return 59;
    case LINUX_ETIMEDOUT: return 60;
    case LINUX_ECONNREFUSED: return 61;
    case LINUX_ELOOP: return 62;
    case LINUX_ENAMETOOLONG: return 63;
    case LINUX_EHOSTDOWN: return 64;
    case LINUX_EHOSTUNREACH: return 65;
    case LINUX_ENOTEMPTY: return 66;
    case LINUX_EUSERS: return 68;
    case LINUX_EDQUOT: return 69;
    case LINUX_ESTALE: return 70;
    case LINUX_EREMOTE: return 71;
    case LINUX_ENOLCK: return 77;
    case LINUX_ENOSYS: return 78;
    case LINUX_EOVERFLOW: return 84;
    case LINUX_ECANCELED: return 89;
    case LINUX_EIDRM: return 90;
    case LINUX_ENOMSG: return 91;
    case LINUX_EILSEQ: return 92;
    case LINUX_ENODATA: return 93; // ENOATTR
    case LINUX_EBADMSG: return 94;
    case LINUX_EMULTIHOP: return 95;
    case LINUX_ENOLINK: return 97;
    case LINUX_EPROTO: return 100;
    case LINUX_ETIME: return 101;
    case LINUX_ENOTRECOVERABLE: return 104;
    case LINUX_EOWNERDEAD: return 105;
    default: return error > 0 && error <= LINUX_ERANGE ? error : 5;
    }
}

static void darwin_cache_backings_evict(KernelProcess *process, uint64_t start, uint64_t size) {
    DarwinAbiState *st = kernel_darwin_state(process);
    if (!st || !__atomic_load_n(&st->cache_backing_count, __ATOMIC_RELAXED) || !size) return;
    uint64_t end = start + size;
    kernel_darwin_abi_lock(process);
    uint32_t out = 0;
    for (uint32_t i = 0; i < st->cache_backing_count && i < DARWIN_CACHE_BACKINGS_MAX; ++i) {
        DarwinCacheBacking *b = &st->cache_backings[i];
        uint64_t b_end = b->guest_start + b->size;
        if (b->guest_start < end && b_end > start) continue;
        if (out != i) st->cache_backings[out] = *b;
        ++out;
    }
    st->cache_backing_count = out;
    kernel_darwin_abi_unlock(process);
}

static int64_t darwin_mmap(KernelTask *task, GuestSyscall *call) {
    const GuestMemory *memory = task->process->memory;
    const uint64_t flags = call->args[3];
    if (flags & ~(uint64_t)(DARWIN_MAP_SHARED | DARWIN_MAP_PRIVATE | DARWIN_MAP_FIXED | DARWIN_MAP_NORESERVE |
                            DARWIN_MAP_NOEXTEND | DARWIN_MAP_HASSEMAPHORE | DARWIN_MAP_NOCACHE | DARWIN_MAP_JIT |
                            DARWIN_MAP_ANON | DARWIN_MAP_RESILIENT_CODESIGN | DARWIN_MAP_RESILIENT_MEDIA |
                            DARWIN_MAP_TRANSLATED_ALLOW_EXECUTE | DARWIN_MAP_UNIX03 | DARWIN_MAP_TPRO))
        return -LINUX_EINVAL;
    if (flags & DARWIN_MAP_JIT) {
        int access = kernel_ptable_check_darwin_sandbox(kernel_cred_table(task->process), task->process->pid,
                                                       kernel_getpid(task), -1, DARWIN_SANDBOX_DYNAMIC_CODE_GENERATION,
                                                       DARWIN_SANDBOX_NO_FILTER, "", NULL);
        if (access && access != -LINUX_ENOSYS) return -LINUX_EINVAL;
    }
    if ((flags & DARWIN_MAP_RESILIENT_CODESIGN) && (call->args[2] & 4)) return -LINUX_EPERM;
    const uint64_t mask = memory->page_size - 1;
    const uint64_t length = call->args[1];
    if (!length || length > SIZE_MAX - mask) return -LINUX_EINVAL;
    if ((flags & DARWIN_MAP_FIXED) && (!call->args[0] || (call->args[0] & mask)))
        return -LINUX_EINVAL;
    const uint64_t prot = call->args[2];
    const int fd = (int)call->args[4];
    const uint64_t file_off = call->args[5];
    if (flags & DARWIN_MAP_TPRO) call->args[2] |= 2; // Shadow virtualizes APRR_EL0; keep TPRO segments writable
    call->args[3] = (flags & (DARWIN_MAP_SHARED | DARWIN_MAP_PRIVATE | DARWIN_MAP_FIXED)) |
                    ((flags & DARWIN_MAP_ANON) ? LINUX_MAP_ANONYMOUS : 0);
    call->number = 222;
    int64_t result = kernel_darwin_linux_syscall(task, call).value;
    call->number = 0;
    if (result >= 0) {
        const uint64_t aligned_len = (length + mask) & ~mask;
        darwin_cache_backings_evict(task->process, (uint64_t)result, aligned_len);
        // Record large read-only private file mappings (e.g., dyld_shared_cache / .car assets
        // mapped directly by dyld_sim) so Darwin snapshot emits zero-copy REGION_RO_FILE.
        if (!(flags & (DARWIN_MAP_ANON | DARWIN_MAP_SHARED)) && (prot & 1) && !(prot & 2) &&
            fd >= 0 && aligned_len >= (1u << 20)) {
            char fpath[256] = "";
            if (darwin_fd_guest_path(task, fd, fpath, sizeof(fpath)) == 0 && fpath[0] == '/') {
                DarwinAbiState *st = kernel_darwin_state(task->process);
                if (st) {
                    kernel_darwin_abi_lock(task->process);
                    if (st->cache_backing_count < DARWIN_CACHE_BACKINGS_MAX) {
                        DarwinCacheBacking *b = &st->cache_backings[st->cache_backing_count++];
                        memset(b, 0, sizeof(*b));
                        b->guest_start = (uint64_t)result;
                        b->size = aligned_len;
                        b->file_offset = file_off;
                        b->writable = 0;
                        snprintf(b->path, sizeof(b->path), "%s", fpath);
                    }
                    kernel_darwin_abi_unlock(task->process);
                }
            }
        }
    }
    return result;
}

static int64_t darwin_xattr(KernelTask *task, const GuestMemory *memory, const uint64_t args[8],
                            KernelFileCall operation, int fd_form) {
    enum { NOFOLLOW = 1, CREATE = 2, REPLACE = 4, NOSECURITY = 8, NODEFAULT = 16, SHOWCOMPRESSION = 32 };
    if (!task->process->files) return -LINUX_ENOSYS;
    int remove = operation == KFILE_REMOVEXATTR;
    uint64_t options = args[remove ? 2 : 5];
    uint64_t supported = (fd_form ? 0 : NOFOLLOW) | NOSECURITY | NODEFAULT | SHOWCOMPRESSION;
    if (operation == KFILE_SETXATTR) supported |= CREATE | REPLACE;
    if ((!remove && args[4]) || (options & ~supported)) return -LINUX_EOPNOTSUPP;
    if ((options & (CREATE | REPLACE)) == (CREATE | REPLACE)) return -LINUX_EINVAL;
    uint64_t form = (fd_form ? KFILE_XATTR_FD : (options & NOFOLLOW) ? KFILE_XATTR_LINK : KFILE_XATTR_PATH) |
                    KFILE_XATTR_UNPREFIXED;
    uint64_t request[6] = {args[0], args[1], remove ? 0 : args[2], remove ? 0 : args[3],
                           (options & (CREATE | REPLACE)) >> 1, form};
    return kernel_files_operation(task->process->files, memory, operation, request);
}

static int darwin_madvise(const GuestMemory *memory, uint64_t address, uint64_t length, int advice) {
    enum { ZERO_WIRED_PAGES = 6, FREE_REUSABLE = 7, CAN_REUSE = 9, PAGEOUT = 10, MADV_ZERO = 11 };
    // The supported advice only affects reclamation and paging. Keeping the pages
    // resident is valid and preserves the bytes backing the engine's translated code.
    if (advice == MADV_ZERO) {
        if (!length) return 0;
        // Reporting ENOTSUP forces xzone_malloc's calloc path to explicitly zero pages rather than
        // assuming the kernel zeroed them on reuse.
        return -LINUX_EOPNOTSUPP;
    }
    if (advice == ZERO_WIRED_PAGES || advice == PAGEOUT) return -LINUX_EOPNOTSUPP;
    if (advice < 0 || advice > CAN_REUSE) return -LINUX_EINVAL;
    if (!guest_user_range((GuestAddress){address}, length)) return -LINUX_EINVAL;
    if (!length) return 0;

    const uint64_t mask = memory->page_size - 1;
    GuestAddress start = {address & ~mask};
    uint64_t end = (address + length + mask) & ~mask;
    uint64_t size = end - start.value;
    if (size > SIZE_MAX || !guest_user_range(start, size) ||
        guest_memory_prefix(memory, start, (size_t)size, 0) != size) return -LINUX_EINVAL;
    if (advice == FREE_REUSABLE &&
        guest_memory_prefix(memory, start, (size_t)size, GUEST_WRITE) != size) return -LINUX_EPERM;
    return 0;
}

static int darwin_map_shared_cache(KernelTask *task, const DarwinHost *darwin,
                                   const uint64_t args[6]) {
    enum { MAX_FILES = 64 };
    GuestMemory *memory = task->process->memory;
    uint64_t *base = &kernel_darwin_state(task->process)->shared_cache_base;
    if (*base) return -LINUX_EEXIST;
    if (!args[0] || args[0] > MAX_FILES || args[2] < args[0] || args[2] > DARWIN_CACHE_MAX_MAPPINGS ||
        !guest_user_range((GuestAddress){args[1]}, args[0] * sizeof(CacheFile)) ||
        !guest_user_range((GuestAddress){args[3]}, args[2] * sizeof(CacheMapping))) return -LINUX_EINVAL;

    // Validate and then map the same descriptor list, even if another thread writes to the
    // guest's array. A shared cache requests executable access to every file that backs it.
    CacheFile files[MAX_FILES];
    size_t file_count = (size_t)args[0];
    if (guest_copy_in(memory, args[1], files, file_count * sizeof(*files))) return -LINUX_EFAULT;
    for (size_t i = 0; i < file_count; ++i) {
        if (files[i].fd == -1) continue; // inline data, never an executable cache segment
        int error = kernel_files_check_exec_map(task->process->files, files[i].fd);
        if (error) return error;
    }
    int protected_code = 0;
    int check_code = kernel_darwin_state(task->process)->platform_code != DARWIN_PLATFORM_CODE_UNKNOWN;
    int result = darwin->map_shared_cache(memory, files, file_count, args[3], (size_t)args[2], base,
                                          check_code ? &protected_code : NULL);
    if (!result && check_code)
        kernel_darwin_set_platform_code(task->process,
            protected_code ? DARWIN_PLATFORM_CODE_VERIFIED : DARWIN_PLATFORM_CODE_UNKNOWN);
    return result;
}

// Direct Darwin calls enter without the BSD syscall locks. Protect the
// region table through validation and copy, outside the ABI lock and any
// host work. A sibling can replace it by changing even an unrelated page.
static int darwin_copy_out_mm_read(KernelTask *task, uint64_t address, const void *data, size_t size) {
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int error = guest_copy_out(task->process->memory, address, data, size);
    kernel_lock_release(task);
    return error;
}

static int64_t darwin_entropy(KernelTask *task, const DarwinHost *darwin, uint64_t address, uint64_t count) {
    unsigned char bytes[256];
    if (count > sizeof(bytes)) return -LINUX_EIO;
    if (!darwin->entropy) return -LINUX_ENOSYS;
    darwin->entropy(bytes, (size_t)count);
    return darwin_copy_out_mm_read(task, address, bytes, (size_t)count);
}

void darwin_audit_sync_initial_flag(DarwinAuditInfo *info) {
    enum { INITIAL_SESSION_ID = 100000, INITIAL_SESSION = 1 };
    if (info->session == INITIAL_SESSION_ID) info->flags |= INITIAL_SESSION;
    else info->flags &= ~(uint64_t)INITIAL_SESSION;
}

DarwinAuditInfo darwin_audit_info(const KernelTask *task) {
    if (kernel_darwin_state(task->process)->audit.session) return kernel_darwin_state(task->process)->audit;
    enum { INITIAL_SESSION_ID = 100000, INITIAL_SESSION = 1, TERMINAL_IPV4 = 4 };
    // The experimental instance has one initial audit session. Its identity is the instance's
    // launch identity, shared through fork and exec and independent of POSIX session changes.
    DarwinAuditInfo info = {
        .uid = kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_identity()->uid),
        .session = INITIAL_SESSION_ID, .flags = INITIAL_SESSION, .terminal_type = TERMINAL_IPV4,
    };
    if (kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid) != 0)
        info.success_mask = info.failure_mask = UINT32_MAX;
    return info;
}

void kernel_darwin_initial_session(KernelTask *task, int32_t session) {
    if (session <= 0 || kernel_darwin_state(task->process)->audit.session) return;
    DarwinAuditInfo info = darwin_audit_info(task);
    info.session = session;
    darwin_audit_sync_initial_flag(&info);
    kernel_darwin_state(task->process)->audit = info;
}

static int darwin_set_audit_info(KernelTask *task, uint64_t address, uint64_t length) {
    const KernelCredentials *cred = kernel_task_cred(task);
    if (cred->euid || !kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN))
        return -LINUX_EPERM;
    DarwinAuditInfo info;
    if (length != sizeof(info)) return -LINUX_EINVAL;
    if (guest_copy_in(task->process->memory, address, &info, sizeof(info))) return -LINUX_EFAULT;
    enum { AU_ASSIGN_ASID = -1, INITIAL_SESSION_ID = 100000, TERMINAL_IPV4 = 4, TERMINAL_IPV6 = 16 };
    int32_t current = darwin_audit_info(task).session;
    if ((info.session != current && info.session != AU_ASSIGN_ASID) ||
        (info.terminal_type != TERMINAL_IPV4 && info.terminal_type != TERMINAL_IPV6))
        return -LINUX_EINVAL;
    if (info.session == AU_ASSIGN_ASID) {
        if (kernel_getpid(task) == 1) {
            if (kernel_darwin_state(task->process)->audit.session || kernel_darwin_state(task->process)->audit_refs)
                return -LINUX_EOPNOTSUPP;
            info.session = current;
        } else {
            int32_t assigned = INITIAL_SESSION_ID + kernel_getpid(task);
            if (assigned == current) ++assigned;
            info.session = assigned;
        }
    }
    darwin_audit_sync_initial_flag(&info);
    kernel_darwin_state(task->process)->audit = info;
    return 0;
}

int darwin_translate_access_mode(KernelTask *task, uint64_t darwin_mode, int eaccess, uint64_t *out_mode) {
    enum {
        DARWIN_READ_OK = 1u << 9, DARWIN_WRITE_OK = 1u << 10, DARWIN_EXECUTE_OK = 1u << 11,
        DARWIN_DELETE_OK = 1u << 12, DARWIN_APPEND_OK = 1u << 13, DARWIN_RMFILE_OK = 1u << 14,
        DARWIN_RATTR_OK = 1u << 15, DARWIN_WATTR_OK = 1u << 16,
        DARWIN_REXT_OK = 1u << 17, DARWIN_WEXT_OK = 1u << 18,
        DARWIN_RPERM_OK = 1u << 19, DARWIN_WPERM_OK = 1u << 20, DARWIN_CHOWN_OK = 1u << 21,
        DARWIN_EXT_MASK = 0x003ffe00u,
    };
    if (darwin_mode & ~(uint64_t)(7u | DARWIN_EXT_MASK)) return -LINUX_EINVAL;
    if (darwin_mode & DARWIN_CHOWN_OK) {
        const KernelCredentials *cred = kernel_task_cred(task);
        uint32_t uid = eaccess ? cred->euid : cred->uid;
        if (uid != 0) return -LINUX_EACCES;
    }
    uint64_t mode = darwin_mode & 7u;
    if (darwin_mode & DARWIN_READ_OK) mode |= 4u;
    if (darwin_mode & (DARWIN_WRITE_OK | DARWIN_DELETE_OK | DARWIN_APPEND_OK | DARWIN_RMFILE_OK |
                       DARWIN_WATTR_OK | DARWIN_WEXT_OK | DARWIN_WPERM_OK))
        mode |= 2u;
    if (darwin_mode & DARWIN_EXECUTE_OK) mode |= 1u;
    // _RATTR_OK / _REXT_OK / _RPERM_OK succeed on any accessible existing path (F_OK).
    *out_mode = mode;
    return 0;
}

static int darwin_access_extended(KernelTask *task, const GuestMemory *memory, const uint64_t args[8]) {
    enum {
        ACCESSX_MAX_DESCRIPTORS = 100,
        ACCESSX_MAX_TABLESIZE = 16 * 1024,
        DARWIN_R_OK = 4, DARWIN_W_OK = 2, DARWIN_X_OK = 1,
        DARWIN_READ_OK = 1 << 9, DARWIN_WRITE_OK = 1 << 10, DARWIN_EXECUTE_OK = 1 << 11,
        DARWIN_DELETE_OK = 1 << 12, DARWIN_APPEND_OK = 1 << 13, DARWIN_RMFILE_OK = 1 << 14,
        DARWIN_WATTR_OK = 1 << 16, DARWIN_WEXT_OK = 1 << 18,
        DARWIN_WPERM_OK = 1 << 20, DARWIN_CHOWN_OK = 1 << 21,
    };
    typedef struct {
        uint32_t name_offset;
        int32_t flags;
        int32_t pad[2];
    } DarwinAccessxDescriptor;

    const uint64_t entries_va = args[0], results_va = args[2];
    const size_t size = (size_t)args[1];
    const uint32_t req_uid = (uint32_t)args[3];
    if (!entries_va || !results_va || size < sizeof(DarwinAccessxDescriptor) || size > ACCESSX_MAX_TABLESIZE)
        return -LINUX_EINVAL;
    const KernelCredentials *cred = kernel_task_cred(task);
    uint32_t check_uid = req_uid == UINT32_MAX ? cred->euid : req_uid;
    if (check_uid != cred->euid && cred->euid != 0) return -LINUX_EPERM;

    uint8_t *buf = malloc(size);
    if (!buf) return -LINUX_ENOMEM;
    if (guest_copy_in(memory, entries_va, buf, size)) {
        free(buf);
        return -LINUX_EFAULT;
    }
    DarwinAccessxDescriptor first;
    memcpy(&first, buf, sizeof(first));
    if (first.name_offset < sizeof(DarwinAccessxDescriptor) || first.name_offset >= size ||
        (first.name_offset % sizeof(DarwinAccessxDescriptor)) != 0) {
        free(buf);
        return -LINUX_EINVAL;
    }
    size_t count = first.name_offset / sizeof(DarwinAccessxDescriptor);
    if (!count || count > ACCESSX_MAX_DESCRIPTORS) {
        free(buf);
        return -LINUX_EINVAL;
    }

    int32_t results[ACCESSX_MAX_DESCRIPTORS];
    const char *cur_path = NULL;
    KernelFiles *files = task->process->files;
    for (size_t i = 0; i < count; ++i) {
        DarwinAccessxDescriptor desc;
        memcpy(&desc, buf + i * sizeof(desc), sizeof(desc));
        if (desc.name_offset != 0) {
            if (desc.name_offset < count * sizeof(desc) || desc.name_offset >= size ||
                !memchr(buf + desc.name_offset, 0, size - desc.name_offset)) {
                free(buf);
                return -LINUX_EINVAL;
            }
            cur_path = (const char *)(buf + desc.name_offset);
        }
        if (!cur_path || !*cur_path) {
            results[i] = darwin_abi_errno(LINUX_ENOENT);
            continue;
        }
        KernelPath path;
        KernelStat st = {0};
        int err = kernel_path_resolve_stat(files, KERNEL_AT_FDCWD, cur_path, KERNEL_PATH_FOLLOW, &path, &st);
        if (err) {
            results[i] = darwin_abi_errno(-err);
            continue;
        }
        if (!st.mode && path.mount->ops->stat)
            err = path.mount->ops->stat(path.mount->fs, path.node, path.rest, 0, &st);
        int rofs = path.mount && (path.mount->flags & KERNEL_MOUNT_READ_ONLY);
        char canonical[DARWIN_PATH_MAX] = "";
        int have_canon = !kernel_path_guest_name(&path, canonical, sizeof(canonical));
        const char *mnt_prefix = path.mount ? path.mount->prefix : "/";
        kernel_path_release(&path);
        if (err) {
            results[i] = darwin_abi_errno(-err);
            continue;
        }
        uint32_t mode = st.mode;
        int is_dir = (mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR;
        uint32_t rwx;
        if (check_uid == 0) {
            rwx = 4u | 2u | ((is_dir || (mode & 0111u)) ? 1u : 0u);
        } else {
            uint32_t shift = (check_uid == st.uid) ? 6u : ((cred->egid == st.gid) ? 3u : 0u);
            rwx = (mode >> shift) & 7u;
        }
        uint32_t f = (uint32_t)desc.flags;
        int want_r = (f & (DARWIN_R_OK | DARWIN_READ_OK)) != 0;
        int want_w = (f & (DARWIN_W_OK | DARWIN_WRITE_OK | DARWIN_APPEND_OK | DARWIN_RMFILE_OK |
                           DARWIN_WATTR_OK | DARWIN_WEXT_OK | DARWIN_WPERM_OK | DARWIN_DELETE_OK)) != 0;
        int want_x = (f & (DARWIN_X_OK | DARWIN_EXECUTE_OK)) != 0;
        int want_chown = (f & DARWIN_CHOWN_OK) != 0;
        int denied = 0;
        if (want_w && rofs) denied = LINUX_EROFS;
        else if (want_chown && check_uid != 0) denied = LINUX_EPERM;
        else if ((want_r && !(rwx & 4u)) || (want_w && !(rwx & 2u)) || (want_x && !(rwx & 1u)))
            denied = LINUX_EACCES;
        if (!denied && have_canon && (want_r || want_w)) {
            const DarwinSandboxFile sfile = {.path = canonical, .mount_path = mnt_prefix, .mode = st.mode};
            uint32_t op = want_w ? KERNEL_POLICY_WRITE_DATA : KERNEL_POLICY_READ_DATA;
            int sb = kernel_ptable_darwin_sandbox_file(kernel_cred_table(task->process), task->process->pid, op, &sfile);
            if (sb > 0) denied = LINUX_EPERM;
            else if (sb < 0) denied = -sb;
        }
        results[i] = denied ? darwin_abi_errno(denied) : 0;
    }
    free(buf);
    if (guest_copy_out(memory, results_va, results, count * sizeof(int32_t)))
        return -LINUX_EFAULT;
    return 0;
}

static int darwin_thread_ids(KernelTask *task, int set, const uint64_t args[8]) {
    DarwinAbiThread *thread = kernel_darwin_thread(task);
    if (!set) {
        if (!thread->has_thread_ids) return -LINUX_ESRCH;
        uint32_t uid = kernel_cred_guest_id(task, KERNEL_UID_MAP, thread->thread_cred.uid);
        uint32_t gid = kernel_cred_guest_id(task, KERNEL_GID_MAP, thread->thread_cred.gid);
        const GuestMemory *memory = task->process->memory;
        return guest_copy_out(memory, args[0], &uid, sizeof(uid)) ||
               guest_copy_out(memory, args[1], &gid, sizeof(gid)) ? -LINUX_EFAULT : 0;
    }
    const uint32_t none = UINT32_MAX - 100; // KAUTH_UID_NONE
    if ((uint32_t)args[0] == none) {
        if (!thread->has_thread_ids) return -LINUX_EPERM;
        task->cred_override = NULL;
        thread->has_thread_ids = 0;
        thread->thread_cred = (KernelCredentials){0};
        return 0;
    }
    if (thread->has_thread_ids) return -LINUX_EPERM;
    KernelCredentials cred = *kernel_task_cred(task);
    uint32_t root = kernel_cred_canonical_id(task, KERNEL_UID_MAP, 0);
    if (root == UINT32_MAX || cred.euid != root) return -LINUX_EPERM;
    uint32_t uid = kernel_cred_canonical_id(task, KERNEL_UID_MAP, (uint32_t)args[0]);
    uint32_t gid = kernel_cred_canonical_id(task, KERNEL_GID_MAP, (uint32_t)args[1]);
    if (uid == UINT32_MAX || gid == UINT32_MAX) return -LINUX_EINVAL;
    // Drop supplementary groups before dropping the ability to change them.
    int error = kernel_cred_setgroups(&cred, &gid, 1);
    if (!error) error = kernel_cred_setresgid(&cred, gid, gid, gid);
    if (!error) error = kernel_cred_setresuid(&cred, uid, uid, uid, root);
    if (error) return error;
    thread->thread_cred = cred;
    thread->has_thread_ids = 1;
    task->cred_override = &thread->thread_cred;
    return 0;
}

static int darwin_set_effective_id(KernelTask *task, KernelIdType type, uint32_t id) {
    uint32_t wanted = kernel_cred_canonical_id(task, type, id);
    if (wanted == UINT32_MAX) return -LINUX_EINVAL;
    KernelCredentials cred = *kernel_task_cred(task);
    uint32_t root = kernel_cred_canonical_id(task, KERNEL_UID_MAP, 0);
    uint32_t real = type == KERNEL_UID_MAP ? cred.uid : cred.gid;
    uint32_t saved = type == KERNEL_UID_MAP ? cred.suid : cred.sgid;
    if (wanted != real && wanted != saved && cred.euid != root) return -LINUX_EPERM;
    int error = type == KERNEL_UID_MAP ? kernel_cred_setresuid(&cred, UINT32_MAX, wanted, UINT32_MAX, root) :
                                       kernel_cred_setresgid(&cred, UINT32_MAX, wanted, UINT32_MAX);
    if (error) return error;
    if (!memcmp(&cred, kernel_task_cred(task), sizeof(cred))) return 0;
    for (KernelTask *thread = task->process->tasks; thread; thread = thread->next_task) {
        kernel_cred_commit(thread, &cred);
        thread->secure_exec = 1;
    }
    return 0;
}

int darwin_external_service_allowed(const KernelTask *task) {
    return !kernel_ptable_darwin_external_root(kernel_cred_table(task->process));
}

static DarwinAuditInfo darwin_audit_query(KernelTask *task, const DarwinHost *darwin) {
    enum { HEADLESS = 1, GRAPHICS = 2, HAS_GRAPHICS_ACCESS = 0x10 };
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinAuditInfo info = darwin_audit_info(task);
    darwin_audit_sync_initial_flag(&info);
    if (!state->audit_graphics) {
        state->audit_graphics = HEADLESS;
        KernelProcessTable *ptable = kernel_cred_table(task->process);
        if (ptable && ptable->records && (ptable->records->flags & KERNEL_PID_TABLE_DARWIN_BOOT)) {
            state->audit_graphics = GRAPHICS;
        } else if (kernel_ptable_darwin_external_root(ptable) &&
                   (getenv("ELFRUN_GRAPHICS") || getenv("ELFRUN_LAUNCHD_PLIST"))) {
            state->audit_graphics = GRAPHICS;
        } else if (darwin_external_service_allowed(task) && darwin->service_has_graphics &&
                   darwin->service_has_graphics()) {
            state->audit_graphics = GRAPHICS;
        }
    }
    if (state->audit_graphics == GRAPHICS) info.flags |= HAS_GRAPHICS_ACCESS;
    return info;
}

static int darwin_auditon(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    enum { GET_SESSION_INFO = 32, GET_SESSION_FLAGS = 39 };
    int access = kernel_ptable_darwin_sandbox_audit(kernel_cred_table(task->process), task->process->pid);
    if (access) return access > 0 ? -LINUX_EPERM : access;
    const GuestMemory *memory = task->process->memory;
    DarwinAuditInfo info = darwin_audit_query(task, darwin);
    switch (args[0]) {
    case GET_SESSION_INFO: {
        DarwinAuditInfo query;
        if (args[2] != sizeof(query)) return -LINUX_EINVAL;
        int error = guest_copy_in(memory, args[1], &query, sizeof(query));
        if (error) return error;
        if (query.session < 100000) return -LINUX_EINVAL;
        info.session = query.session;
        darwin_audit_sync_initial_flag(&info);
        return guest_copy_out(memory, args[1], &info, sizeof(info));
    }
    case GET_SESSION_FLAGS:
        if (args[2] != sizeof(info.flags)) return -LINUX_EINVAL;
        return guest_copy_out(memory, args[1], &info.flags, sizeof(info.flags));
    default:
        return -LINUX_ENOSYS;
    }
}

uint32_t darwin_process_version(KernelProcessTable *table, int32_t pid) {
    KernelPidRecord record;
    KernelDarwinRecord record_darwin;
    if (table && !kernel_ptable_darwin_get(table, pid, &record, &record_darwin)) return kernel_darwin_process_version(&record, &record_darwin);
    return kernel_darwin_pid_version((uint32_t)pid);
}

void darwin_audit_token(KernelTask *task, uint32_t token[8]) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinAuditInfo info = darwin_audit_info(task);
    const KernelCredentials *cred = kernel_task_cred(task);
    int32_t pid = task->process->pid;
    uint32_t version;
    if (__atomic_load_n(&state->cached_pid_version_pid, __ATOMIC_ACQUIRE) == pid) {
        version = __atomic_load_n(&state->cached_pid_version, __ATOMIC_RELAXED);
    } else {
        version = darwin_process_version(kernel_cred_table(task->process), pid);
        __atomic_store_n(&state->cached_pid_version, version, __ATOMIC_RELAXED);
        __atomic_store_n(&state->cached_pid_version_pid, pid, __ATOMIC_RELEASE);
    }
    token[0] = info.uid;
    token[1] = kernel_cred_guest_id(task, KERNEL_UID_MAP, cred->euid);
    token[2] = kernel_cred_guest_id(task, KERNEL_GID_MAP, cred->egid);
    token[3] = kernel_cred_guest_id(task, KERNEL_UID_MAP, cred->uid);
    token[4] = kernel_cred_guest_id(task, KERNEL_GID_MAP, cred->gid);
    token[5] = (uint32_t)kernel_getpid(task);
    token[6] = (uint32_t)info.session;
    token[7] = version;
}

static int darwin_csops(KernelTask *task, const uint64_t args[8], int audit) {
    enum {
        CS_OPS_STATUS = 0, CS_OPS_MARKINVALID = 1, CS_OPS_MARKHARD = 2, CS_OPS_MARKKILL = 3,
        CS_OPS_CDHASH = 5, CS_OPS_PIDOFFSET = 6, CS_OPS_ENTITLEMENTS_BLOB = 7,
        CS_OPS_MARKRESTRICT = 8, CS_OPS_SET_STATUS = 9, CS_OPS_IDENTITY = 11,
        CS_OPS_CLEARINSTALLER = 12, CS_OPS_CLEARPLATFORM = 13, CS_OPS_TEAMID = 14,
        CS_OPS_CLEAR_LV = 15, CS_OPS_DER_ENTITLEMENTS_BLOB = 16, CS_OPS_VALIDATION_CATEGORY = 17,
    };
    unsigned operation = (uint32_t)args[1];
    if (operation == CS_OPS_MARKINVALID || operation == CS_OPS_MARKHARD || operation == CS_OPS_MARKKILL ||
        operation == CS_OPS_MARKRESTRICT || operation == CS_OPS_SET_STATUS ||
        operation == CS_OPS_CLEARINSTALLER || operation == CS_OPS_CLEARPLATFORM || operation == CS_OPS_CLEAR_LV)
        return 0;
    if (operation != CS_OPS_STATUS && operation != CS_OPS_CDHASH && operation != CS_OPS_PIDOFFSET &&
        operation != CS_OPS_ENTITLEMENTS_BLOB && operation != CS_OPS_IDENTITY && operation != CS_OPS_TEAMID &&
        operation != CS_OPS_DER_ENTITLEMENTS_BLOB && operation != CS_OPS_VALIDATION_CATEGORY)
        return -LINUX_ENOSYS;
    int32_t pid = (int32_t)args[0];
    if (!pid) pid = kernel_getpid(task);
    const GuestMemory *memory = task->process->memory;
    uint32_t version = 0;
    if (audit) {
        uint32_t token[8];
        if (!args[4]) return -LINUX_EINVAL;
        if (guest_copy_in(memory, args[4], token, sizeof(token))) return -LINUX_EFAULT;
        if (token[5] != (uint32_t)pid || !token[7]) return -LINUX_ESRCH;
        version = token[7];
    }
    KernelProcessTable *table = kernel_cred_table(task->process);
    int32_t observer = task->process->pid;
    int is_entitlements = operation == CS_OPS_DER_ENTITLEMENTS_BLOB || operation == CS_OPS_ENTITLEMENTS_BLOB;
    int result = kernel_ptable_darwin_sandbox_codesign(table, observer, pid, is_entitlements);
    if (result) return result < 0 ? result : -LINUX_EPERM;
    if (operation == CS_OPS_STATUS || operation == CS_OPS_VALIDATION_CATEGORY) {
        uint32_t status = 0;
        KernelDarwinEntitlements ent = {0};
        result = kernel_ptable_darwin_signature(table, observer, pid, version, &status,
                                                operation == CS_OPS_VALIDATION_CATEGORY ? &ent : NULL,
                                                KERNEL_DARWIN_SIGNING_METADATA);
        if (result || !args[2]) return result;
        if (operation == CS_OPS_VALIDATION_CATEGORY) {
            uint32_t cat = 10u; // CS_VALIDATION_CATEGORY_NONE (ad-hoc / unsigned)
            if (status & 0x04000000u) cat = 1u; // CS_VALIDATION_CATEGORY_PLATFORM
            else if (ent.team_id[0]) cat = 6u;  // CS_VALIDATION_CATEGORY_DEVELOPER_ID
            if (args[3] < sizeof(cat)) return -LINUX_ERANGE;
            return guest_copy_out(memory, args[2], &cat, sizeof(cat));
        }
        return guest_copy_out(memory, args[2], &status, sizeof(status));
    }

    KernelDarwinEntitlements *entitlements = malloc(sizeof(*entitlements));
    if (!entitlements) return -LINUX_ENOMEM;
    int names = operation == CS_OPS_IDENTITY || operation == CS_OPS_TEAMID;
    result = kernel_ptable_darwin_signature(table, observer, pid, version, NULL, entitlements,
                                            names || operation == CS_OPS_CDHASH || operation == CS_OPS_PIDOFFSET
                                                ? KERNEL_DARWIN_SIGNING_METADATA
                                                : KERNEL_DARWIN_SIGNING_BLOBS);
    if (operation == CS_OPS_CDHASH) {
        if (!result) {
            if (!entitlements->has_cdhash) result = -LINUX_ENOEXEC;
            else if (args[3] < sizeof(entitlements->cdhash)) result = -LINUX_ERANGE;
            else result = guest_copy_out(memory, args[2], entitlements->cdhash, sizeof(entitlements->cdhash));
        }
        free(entitlements);
        return result;
    }
    if (operation == CS_OPS_PIDOFFSET) {
        if (!result) {
            uint64_t offset = 0;
            if (args[3] < sizeof(offset)) result = -LINUX_ERANGE;
            else result = guest_copy_out(memory, args[2], &offset, sizeof(offset));
        }
        free(entitlements);
        return result;
    }
    if (names) {
        if (!result) {
            const char *str = operation == CS_OPS_IDENTITY ? entitlements->identity : entitlements->team_id;
            if (!str[0]) result = operation == CS_OPS_TEAMID ? -LINUX_ENOENT : -LINUX_ENOEXEC;
            else {
                size_t id_len = strlen(str) + 1;
                uint32_t total = (uint32_t)(8 + id_len);
                uint32_t header[2] = {0, __builtin_bswap32(total)};
                if (args[3] < sizeof(header)) result = -LINUX_ERANGE;
                else if (args[3] < total) {
                    result = guest_copy_out(memory, args[2], header, sizeof(header));
                    if (!result) result = -LINUX_ERANGE;
                } else {
                    uint8_t buf[8 + sizeof(entitlements->identity)];
                    memcpy(buf, header, sizeof(header));
                    memcpy(buf + 8, str, id_len);
                    result = guest_copy_out(memory, args[2], buf, total);
                }
            }
        }
        free(entitlements);
        return result;
    }
    if (result == -LINUX_EINVAL) {
        uint32_t empty[2] = {0, 0};
        free(entitlements);
        if (args[3] < sizeof(empty)) return -LINUX_ERANGE;
        return guest_copy_out(memory, args[2], empty, sizeof(empty));
    }
    if (!result) {
        const uint8_t *blob = operation == CS_OPS_ENTITLEMENTS_BLOB ? entitlements->xml_bytes : entitlements->bytes;
        uint32_t blob_size = operation == CS_OPS_ENTITLEMENTS_BLOB ? entitlements->xml_size : entitlements->size;
        uint32_t header[2] = {0, __builtin_bswap32(blob_size)};
        if (args[3] < sizeof(header)) result = -LINUX_ERANGE;
        else if (blob_size && args[3] >= blob_size) result = guest_copy_out(memory, args[2], blob, blob_size);
        else {
            result = guest_copy_out(memory, args[2], header, sizeof(header));
            if (!result && blob_size) result = -LINUX_ERANGE;
        }
    }
    free(entitlements);
    return result;
}

static int64_t darwin_proc_info(KernelTask *task, const uint64_t args[6]) {
    enum { LISTPIDS = 1, PIDINFO = 2, SETCONTROL = 5, TERMINATE = 7, DIRTYCONTROL = 8,
           SELFSET_THREADNAME = 2, THREAD_NAME_MAX = 64,
           DIRTY_TRACKED = 1, DIRTY_IS_DIRTY = 4,
           BSD_INFO = 3, TASK_INFO = 4, VNODE_PATH_INFO = 9, PATH_INFO = 11, BSD_SHORT = 13, UNIQUE_ID = 17, BSD_UNIQUE = 18, COALITION_INFO = 20,
           PLATFORM_INFO = 30, LP64 = 0x10, INEXIT = 4, EXECED = 0x4000,
           RUNNING = 2, STOPPED = 4, ZOMBIE = 5 };
    KernelProcessTable *table = kernel_cred_table(task->process);
    int32_t pid = task->process->pid;
    if (args[0] == TERMINATE) {
        int32_t target = (int32_t)args[1];
        if (target <= 0) return -LINUX_EINVAL;
        // XNU proc_terminate(): SIGKILL when tracked and clean, otherwise SIGTERM; returns signal sent.
        int flags = table ? kernel_ptable_darwin_dirty(table, pid, target, kernel_task_cred(task),
                                                       KERNEL_DARWIN_DIRTY_GET, 0) : -1;
        int sig = (flags >= 0 && (flags & DIRTY_TRACKED) && !(flags & DIRTY_IS_DIRTY)) ? 9 : 15;
        int err = kernel_kill(task, target, sig);
        return err < 0 ? err : sig;
    }
    if (args[0] == LISTPIDS) {
        unsigned type = (uint32_t)args[1];
        uint32_t filter = (uint32_t)args[2];
        if (type == KERNEL_DARWIN_PROC_UID || type == KERNEL_DARWIN_PROC_RUID)
            filter = kernel_cred_canonical_id(task, KERNEL_UID_MAP, filter);
        int32_t ids[KERNEL_PID_SLOTS];
        int count = kernel_ptable_darwin_listpids(table, pid, type, filter, args[4] ? ids : NULL,
                                                  (uint32_t)args[5] / sizeof(ids[0]));
        if (count < 0) return count;
        if (!args[4]) return (count + 20) * sizeof(ids[0]); // XNU's allowance for new processes
        if (!count) return 0;
        size_t size = (size_t)count * sizeof(ids[0]);
        int error = guest_copy_out(task->process->memory, args[4], ids, size);
        return error ? error : (int64_t)size;
    }
    if (args[0] == DIRTYCONTROL)
        return kernel_ptable_darwin_dirty(table, pid, (int32_t)args[1],
                                         kernel_task_cred(task), (uint32_t)args[2], (uint32_t)args[3]);
    if (args[0] == SETCONTROL && args[2] == SELFSET_THREADNAME) {
        if (args[1] != (uint64_t)kernel_getpid(task)) return -LINUX_EINVAL;
        int error = kernel_ptable_darwin_proc_access(table, pid, pid, DARWIN_SANDBOX_PROCESS_SETCONTROL);
        if (error) return error;
        char name[THREAD_NAME_MAX] = {0};
        uint32_t size = (uint32_t)args[5];
        if (size >= sizeof(name)) return -LINUX_ENAMETOOLONG;
        if (size && guest_copy_in(task->process->memory, args[4], name, size)) return -LINUX_EFAULT;
        kernel_task_set_comm(task, name);
        return 0;
    }
    if (args[0] != PIDINFO) return -LINUX_ENOSYS;
    if (args[2] == PATH_INFO) {
        if (args[5] < DARWIN_PATH_MAX) return -LINUX_ENOMEM;
        if (args[5] > 4 * DARWIN_PATH_MAX) return -LINUX_EOVERFLOW;
        if (!args[1] || args[1] > INT32_MAX) return -LINUX_ESRCH;
        char path[DARWIN_PATH_MAX] = {0};
        if (!table) return -LINUX_ESRCH;
        int error = kernel_ptable_darwin_pidpath(table, pid, (int32_t)args[1], path, sizeof(path));
        if (error) return error;
        return guest_copy_out(task->process->memory, args[4], path, strlen(path) + 1);
    }
    size_t size;
    switch (args[2]) {
    case BSD_INFO: size = sizeof(DarwinProcBsdInfo); break;
    case TASK_INFO: size = 96; break;
    case VNODE_PATH_INFO: size = 2352; break;
    case BSD_SHORT: size = sizeof(DarwinProcBsdShortInfo); break;
    case UNIQUE_ID: size = sizeof(DarwinProcUniqueInfo); break;
    case BSD_UNIQUE: size = sizeof(DarwinProcBsdUniqueInfo); break;
    case COALITION_INFO: size = sizeof(DarwinProcCoalitionInfo); break;
    case PLATFORM_INFO: size = sizeof(uint32_t); break;
    default: return -LINUX_ENOSYS;
    }
    if (args[5] < size) return -LINUX_ENOMEM;
    if (!args[1] || args[1] > INT32_MAX) return -LINUX_ESRCH;
    int32_t visible = (int32_t)args[1];
    const int self = visible == kernel_getpid(task);
    const KernelCredentials *caller = kernel_task_cred(task);
    KernelPidRecord record = {.id = visible, .state = KERNEL_PID_RUNNING, .cred = *caller};
    KernelDarwinRecord record_darwin = {0};
    if (table) {
        const KernelCredentials *same_user = !self && (args[2] == BSD_INFO || args[2] == BSD_UNIQUE) ? caller : NULL;
        int include_zombie = args[2] != COALITION_INFO && args[3] != 0;
        int error = kernel_ptable_darwin_pidinfo(table, pid, visible, include_zombie, same_user, &record, &record_darwin);
        if (error) return error;
    } else if (self) {
        record.identity = (uint32_t)task->process->pid;
        memcpy(record_darwin.executable_uuid, kernel_darwin_state(task->process)->executable_uuid, sizeof(record_darwin.executable_uuid));
    } else {
        return -LINUX_ESRCH;
    }
    if (args[2] == PLATFORM_INFO) {
        if (!record_darwin.build_platform) return -LINUX_ENOSYS;
        int error = guest_copy_out(task->process->memory, args[4], &record_darwin.build_platform, size);
        return error ? error : (int64_t)size;
    }
    if (args[2] == TASK_INFO) {
        uint8_t zero[96] = {0};
        int error = guest_copy_out(task->process->memory, args[4], zero, sizeof(zero));
        return error ? error : (int64_t)sizeof(zero);
    }
    if (args[2] == VNODE_PATH_INFO) {
        uint8_t buf[2352] = {0};
        // pvi_cdir.vip_path at offset 152, pvi_rdir.vip_path at offset 1328
        buf[152] = '/';
        buf[1328] = '/';
        int error = guest_copy_out(task->process->memory, args[4], buf, sizeof(buf));
        return error ? error : (int64_t)sizeof(buf);
    }
    if (args[2] == COALITION_INFO) {
        DarwinProcCoalitionInfo info = {0};
        _Static_assert(sizeof(info.id) == sizeof(record_darwin.coalitions.id), "Darwin coalition types");
        memcpy(info.id, record_darwin.coalitions.id, sizeof(info.id));
        int error = guest_copy_out(task->process->memory, args[4], &info, size);
        return error ? error : (int64_t)size;
    }
    DarwinProcBsdUniqueInfo info = {.unique = {.identity = record.identity}};
    if (record.parent || visible != 1) info.unique.parent_identity = record_darwin.parent_identity;
    info.unique.version = (int32_t)kernel_darwin_process_version(&record, &record_darwin);
    if (info.unique.parent_identity)
        info.unique.parent_version = (int32_t)(record_darwin.parent_version ? record_darwin.parent_version :
                                              kernel_darwin_pid_version(info.unique.parent_identity));
    memcpy(info.unique.executable_uuid, record_darwin.executable_uuid, sizeof(info.unique.executable_uuid));

    if (args[2] != UNIQUE_ID) {
        const KernelCredentials *cred = self ? caller : &record.cred;
        DarwinProcBsdInfo *bsd = &info.bsd;
        bsd->flags = LP64 | (record.exiting || record.state == KERNEL_PID_ZOMBIE ? INEXIT : 0);
        if (record.flags & KERNEL_PID_EXECED) bsd->flags |= EXECED;
        bsd->status = record.state == KERNEL_PID_STOPPED ? STOPPED : record.state == KERNEL_PID_ZOMBIE ? ZOMBIE : RUNNING;
        if (record.state == KERNEL_PID_ZOMBIE) bsd->exit_status = kernel_darwin_wait_status(record.status);
        bsd->pid = (uint32_t)record.id;
        bsd->parent_pid = (uint32_t)record.parent;
        bsd->uid = kernel_cred_guest_id(task, KERNEL_UID_MAP, cred->euid);
        bsd->gid = kernel_cred_guest_id(task, KERNEL_GID_MAP, cred->egid);
        bsd->real_uid = kernel_cred_guest_id(task, KERNEL_UID_MAP, cred->uid);
        bsd->real_gid = kernel_cred_guest_id(task, KERNEL_GID_MAP, cred->gid);
        bsd->saved_uid = kernel_cred_guest_id(task, KERNEL_UID_MAP, cred->suid);
        bsd->saved_gid = kernel_cred_guest_id(task, KERNEL_GID_MAP, cred->sgid);
        bsd->pgid = (uint32_t)record.pgid;
        if (args[2] == BSD_SHORT) {
            DarwinProcBsdShortInfo short_info = {
                .pid = bsd->pid, .parent_pid = bsd->parent_pid, .pgid = bsd->pgid, .status = bsd->status,
                .flags = bsd->flags, .uid = bsd->uid, .gid = bsd->gid, .real_uid = bsd->real_uid, .real_gid = bsd->real_gid,
                .saved_uid = bsd->saved_uid, .saved_gid = bsd->saved_gid,
            };
            memcpy(short_info.comm, record.comm, sizeof(short_info.comm));
            int error = guest_copy_out(task->process->memory, args[4], &short_info, sizeof(short_info));
            return error ? error : (int64_t)size;
        }
        bsd->terminal = UINT32_MAX;
        if (self)
            for (int fd = guest_fd_next((task->process->files ? task->process->files->table : NULL), 0); fd >= 0; fd = guest_fd_next((task->process->files ? task->process->files->table : NULL), fd + 1))
                ++bsd->open_files;
        memcpy(bsd->comm, record.comm, sizeof(bsd->comm));
        if (record.start_ns) {
            int64_t started = kernel_clock_realtime_ns() - (kernel_clock_monotonic_ns() - (int64_t)record.start_ns);
            if (started > 0) {
                bsd->start_seconds = (uint64_t)started / 1000000000;
                bsd->start_microseconds = (uint64_t)started % 1000000000 / 1000;
            }
        }
    }
    const void *data = args[2] == UNIQUE_ID ? (const void *)&info.unique : &info;
    int error = guest_copy_out(task->process->memory, args[4], data, size);
    return error ? error : (int64_t)size;
}

// Darwin numbers indexed by the corresponding signal in VMIA's common signal tables.
static const uint8_t darwin_signal_numbers[32] = {
    0, 1, 2, 3, 4, 5, 6, 10, 8, 9, 30, 11, 31, 13, 14, 15,
    7, 20, 19, 17, 18, 21, 22, 16, 24, 25, 26, 27, 28, 23, 29, 12,
};

int32_t kernel_darwin_wait_status(int32_t status) {
    unsigned signal = (unsigned)status & 0x7fu;
    if (signal < sizeof(darwin_signal_numbers)) return (status & ~0x7f) | darwin_signal_numbers[signal];
    return status;
}

uint64_t kernel_darwin_signal_mask(uint64_t value, int encode) {
    uint64_t mask = 0;
    for (unsigned linux_signal = 1; linux_signal < sizeof(darwin_signal_numbers); ++linux_signal) {
        unsigned darwin = darwin_signal_numbers[linux_signal];
        if (!darwin) continue;
        unsigned from = encode ? linux_signal : darwin, to = encode ? darwin : linux_signal;
        if (value & (UINT64_C(1) << (from - 1))) mask |= UINT64_C(1) << (to - 1);
    }
    return mask;
}

static int64_t darwin_coalition(KernelTask *task, const uint64_t args[8]) {
    enum { CREATE = 1, TERMINATE = 2, REAP = 3 };
    const KernelCredentials *cred = kernel_task_cred(task);
    if (kernel_getpid(task) != 1 || cred->euid || !kernel_cred_capable(cred, KERNEL_CAP_SYS_RESOURCE))
        return -LINUX_EPERM;
    KernelProcessTable *table = kernel_cred_table(task->process);
    const GuestMemory *memory = task->process->memory;
    uint64_t id;
    switch (args[0]) {
    case CREATE: {
        if (guest_memory_prefix(memory, (GuestAddress){args[1]}, sizeof(id), GUEST_WRITE) != sizeof(id))
            return -LINUX_EFAULT;
        int error = kernel_ptable_create_coalition(table, task->process->pid, (unsigned)args[2], &id);
        if (!error && (error = guest_copy_out(memory, args[1], &id, sizeof(id)))) {
            kernel_ptable_end_coalition(table, task->process->pid, id, 0);
            kernel_ptable_end_coalition(table, task->process->pid, id, 1);
        }
        return error;
    }
    case TERMINATE: case REAP:
        if (args[2]) return -LINUX_EINVAL;
        if (guest_copy_in(memory, args[1], &id, sizeof(id))) return -LINUX_EFAULT;
        return kernel_ptable_end_coalition(table, task->process->pid, id, args[0] == REAP);
    default: return -LINUX_ENOSYS;
    }
}

static int64_t darwin_coalition_info(KernelTask *task, const uint64_t args[8]) {
    if (args[0] != 2) return -LINUX_ENOSYS; // COALITION_INFO_SET_NAME
    const GuestMemory *memory = task->process->memory;
    uint64_t id, size;
    if (guest_copy_in(memory, args[1], &id, sizeof(id)) || guest_copy_in(memory, args[3], &size, sizeof(size)))
        return -LINUX_EFAULT;
    char name[sizeof(((KernelDarwinCoalition *)0)->name)] = {0};
    if (size >= sizeof(name)) size = sizeof(name) - 1;
    if (size && guest_copy_in(memory, args[2], name, (size_t)size)) return -LINUX_EFAULT;
    return kernel_ptable_name_coalition(kernel_cred_table(task->process), task->process->pid, id, name);
}

static int64_t darwin_coalition_ledger(KernelTask *task, const uint64_t args[8]) {
    if (args[0] != 1) return -LINUX_EINVAL; // COALITION_LEDGER_SET_LOGICAL_WRITES_LIMIT
    const KernelCredentials *cred = kernel_task_cred(task);
    if (cred->euid || !kernel_cred_capable(cred, KERNEL_CAP_SYS_RESOURCE)) return -LINUX_EPERM;
    const GuestMemory *memory = task->process->memory;
    uint64_t id, size;
    int64_t mib;
    if (guest_copy_in(memory, args[1], &id, sizeof(id)) || guest_copy_in(memory, args[3], &size, sizeof(size)))
        return -LINUX_EFAULT;
    if (size != sizeof(mib)) return -LINUX_EINVAL;
    if (guest_copy_in(memory, args[2], &mib, sizeof(mib))) return -LINUX_EFAULT;
    return kernel_ptable_set_coalition_write_limit(kernel_cred_table(task->process), task->process->pid, id, mib);
}

static void darwin_charge_write(KernelTask *task, const DarwinHost *darwin, int fd, uint64_t bytes) {
    KernelProcessTable *table = kernel_cred_table(task->process);
    KernelPidRecord process;
    KernelDarwinRecord state;
    if (!table || kernel_ptable_darwin_get(table, task->process->pid, &process, &state) || !state.coalitions.id[0])
        return;
    GuestFileDescription *file = guest_fd_acquire((task->process->files ? task->process->files->table : NULL), fd);
    if (!file) return;
    KernelStat status;
    int regular = !kernel_file_stat(file, &status) && (status.mode & 0170000u) == 0100000u;
    guest_file_release(file);
    if (regular) {
        uint64_t id = state.coalitions.id[0];
        uint64_t threshold = kernel_ptable_charge_coalition_write(table, id, bytes);
        if (threshold && darwin->coalition_write_limit_exceeded) darwin->coalition_write_limit_exceeded(id, threshold);
    }
}

static void darwin_abi_lock_ensure(DarwinAbiState *state) {
    if (!state->abi_lock_ready) {
        kernel_mutex_init_fair(&state->abi_lock);
        state->abi_lock_ready = 1;
    }
    if (!state->gpu_lock_ready) {
        kernel_mutex_init(&state->gpu_lock);
        state->gpu_lock_ready = 1;
    }
    if (!state->psynch_lock_ready) {
        kernel_mutex_init(&state->psynch_lock);
        state->psynch_lock_ready = 1;
    }
}

static void darwin_signal_posting(KernelProcess *process, int signal) {
    void (*wake)(KernelProcess *, int) =
        __atomic_load_n(&kernel_darwin_state(process)->workqueue_signal, __ATOMIC_ACQUIRE);
    if (wake) wake(process, signal);
}

static void darwin_thread_exit(KernelTask *task) {
    DarwinAbiThread *thread = kernel_darwin_thread(task);
    if (!thread->wait_blocker) return;
    kernel_blocker_destroy(thread->wait_blocker);
    free(thread->wait_blocker);
    thread->wait_blocker = NULL;
}

// The child's signal frames are Darwin's as its parent's are, from a table of its own: the parent may
// end first.
static int darwin_process_forked(KernelProcess *child, const KernelProcess *parent) {
    const DarwinAbiState *from = kernel_darwin_state(parent);
    if (parent->abi != &from->abi) return 0; // it runs a Linux program, or its host has its own table
    int error = kernel_darwin_attach(child);
    if (error) return error;
    DarwinAbiState *state = kernel_darwin_state(child);
    state->abi = from->abi;
    state->linux_abi = from->linux_abi;
    child->abi = &state->abi;
    return 0;
}

static int darwin_runs(const KernelProcess *process) {
    if (kernel_darwin_active(process) || kernel_darwin_in_use(process)) return 1;
    const KernelProcessTable *table = kernel_process_table(process);
    return table && table->records && (table->records->flags & KERNEL_PID_TABLE_DARWIN_BOOT) != 0;
}

const KernelPersonality kernel_darwin_personality = {
    .name = "darwin",
    .number = KERNEL_PERSONALITY_DARWIN,
    .runs = darwin_runs,
    .syscall_return = kernel_darwin_syscall_return,
    .process_forked = darwin_process_forked,
    .signal_posting = darwin_signal_posting,
    .thread_exit = darwin_thread_exit,
    .policy = &kernel_darwin_policy,
};

int kernel_darwin_attach(KernelProcess *process) {
    if (kernel_darwin_state(process)) return 0;
    DarwinAbiState *state = calloc(1, sizeof(*state));
    if (!state) return -LINUX_ENOMEM;
    state->process = process;
    kernel_mutex_init_fair(&state->abi_lock);
    kernel_mutex_init(&state->gpu_lock);
    kernel_mutex_init(&state->psynch_lock);
    state->abi_lock_ready = state->gpu_lock_ready = state->psynch_lock_ready = 1;
    __atomic_store_n(&process->personality_state, state, __ATOMIC_RELEASE);
    // The table after the state it works on: a signal may be posted meanwhile.
    __atomic_store_n(&process->personality, &kernel_darwin_personality, __ATOMIC_RELEASE);
    return 0;
}

void kernel_darwin_detach(KernelProcess *process) {
    DarwinAbiState *state = kernel_darwin_state(process);
    if (!state) return;
    if (process->abi == &state->abi) process->abi = state->linux_abi;
    process->personality = NULL;
    process->personality_state = NULL;
    if (state->abi_lock_ready) kernel_mutex_destroy(&state->abi_lock);
    if (state->gpu_lock_ready) kernel_mutex_destroy(&state->gpu_lock);
    if (state->psynch_lock_ready) kernel_mutex_destroy(&state->psynch_lock);
    free(state);
}

int kernel_darwin_thread_attach(KernelTask *task, const DarwinAbiThread *from) {
    if (!task->personality_thread) task->personality_thread = calloc(1, sizeof(DarwinAbiThread));
    DarwinAbiThread *thread = kernel_darwin_thread(task);
    if (!thread) return -LINUX_ENOMEM;
    if (from) *thread = *from;
    else memset(thread, 0, sizeof(*thread));
    task->cred_override = thread->has_thread_ids ? &thread->thread_cred : NULL;
    return 0;
}

// The calling thread's Darwin state when it is one of `process`'s, or what the relay calls core as.
static DarwinAbiThread *darwin_current_thread(const KernelProcess *process) {
    return kernel_current && kernel_current->process == process ? kernel_darwin_thread(kernel_current) : NULL;
}

void kernel_darwin_abi_lock(KernelProcess *process) {
    DarwinAbiState *state = kernel_darwin_state(process);
    darwin_abi_lock_ensure(state);
    kernel_mutex_lock(&state->abi_lock);
    DarwinAbiThread *self = darwin_current_thread(process);
    if (self) self->abi_lock_held = 1;
}

static inline void darwin_abi_unlock_raw(KernelProcess *process, DarwinAbiState *state) {
    if (state->workqueue.opened &&
        atomic_load_explicit(&state->workqueue.signal_pending_bits, memory_order_relaxed))
        kernel_darwin_workqueue_flush_signals(process);
    kernel_mutex_unlock(&state->abi_lock);
    if (state->workqueue.opened) {
        if (atomic_load_explicit(&state->workqueue.signal_pending_bits, memory_order_seq_cst) &&
            kernel_mutex_trylock(&state->abi_lock)) {
            kernel_darwin_workqueue_flush_signals(process);
            kernel_mutex_unlock(&state->abi_lock);
        }
    }
}

void kernel_darwin_abi_unlock(KernelProcess *process) {
    DarwinAbiState *state = kernel_darwin_state(process);
    DarwinAbiThread *self = darwin_current_thread(process);
    if (self) self->abi_lock_held = 0;
    if (state->abi_lock_ready) darwin_abi_unlock_raw(process, state);
}

void kernel_darwin_wait_unlock(KernelTask *task, const DarwinHost *darwin) {
    if (task->record.log) record_step(task, REC_BLOCK, 0);
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (kernel_darwin_thread(task)->abi_lock_held && state->abi_lock_ready) {
        darwin_abi_unlock_raw(task->process, state);
    }
    if (darwin && darwin->unlock_before_wait) darwin->unlock_before_wait();
}

void kernel_darwin_wait_lock(KernelTask *task, const DarwinHost *darwin) {
    if (darwin && darwin->lock_after_wait) darwin->lock_after_wait();
    if (task->record.log) record_step(task, REC_UNBLOCK, 0);
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (kernel_darwin_thread(task)->abi_lock_held && state->abi_lock_ready) {
        kernel_mutex_lock(&state->abi_lock);
    }
}

GuestSyscallResult kernel_darwin_linux_syscall(KernelTask *task, const GuestSyscall *call) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    int relock = kernel_darwin_thread(task)->abi_lock_held && state->abi_lock_ready;
    if (relock) {
        kernel_darwin_thread(task)->abi_lock_held = 0;
        darwin_abi_unlock_raw(task->process, state);
    }
    void *saved_regs = task->regs;
    GuestSyscall forwarded = *call;
    if (!forwarded.regs) forwarded.regs = saved_regs;
    GuestSyscallResult r = linux_aarch64_syscall(task, &forwarded);
    task->regs = saved_regs;
    kernel_lock_release(task);
    if (relock) {
        darwin_abi_lock_ensure(state);
        kernel_mutex_lock(&state->abi_lock);
        kernel_darwin_thread(task)->abi_lock_held = 1;
    }
    return r;
}

// Opt-in locking: only syscalls that touch process->darwin mutable state (Mach IPC,
// workqueue, psynch/ulock, shared_region, audit_session, sandbox, work_interval) acquire
// abi_lock. All pure BSD POSIX/VFS/FD/socket/signal/mm/sysctl syscalls run without it,
// matching XNU where BSD subsystems never contend on Mach IPC space locks.

static int darwin_syscall_needs_psynch_lock(int64_t number) {
    return (number >= 297 && number <= 309) || number == 312;
}

static int darwin_syscall_needs_abi_lock(int64_t number) {
    if (number < 0) {
        switch (number) {
        case -10: case -12: case -14: case -15: // mach_vm_allocate/deallocate/protect/map (uses MM lock only)
        case -28: case -89:                     // mach_task_self, mach_timebase_info
        case -59: case -60: case -61:           // swtch_pri, swtch, thread_switch (sched_yield only)
            return 0;
        default:
            return 1;
        }
    }
    switch (number) {
    case 294: case 536: // shared_region_check_np, shared_region_map_and_slide_2_np
    case 334: case 423: // __semwait_signal, __semwait_signal_nocancel
    case 358: case 428: case 429: case 430: case 431: case 432: // setaudit_addr, audit_session_*, fileport_*
    case 360: case 361: case 366: case 367: case 368: case 374: case 375: case 478: case 530: // bsdthread / workq / kevent_qos / kevent_id / kqueue_workloop_ctl
    case 381: // __mac_syscall
    case 499: // work_interval_ctl
        return 1;
    default:
        return 0;
    }
}

static int darwin_validate_guest_library(KernelTask *task, const DarwinHost *host, int fd, uint64_t address) {
    const GuestMemory *memory = task->process->memory;
    if (!kernel_darwin_state(task->process)->executable_signer_verified)
        return host->validate_library ? host->validate_library(memory, fd, address) : -LINUX_ENOSYS;

    // fchecklv_t begins with the file offset of the Mach-O image selected by dyld.
    uint64_t offset;
    if (guest_copy_in(memory, address, &offset, sizeof(offset))) return -LINUX_EFAULT;
    GuestFileDescription *file = guest_fd_acquire(kernel_process_fds(task->process), fd);
    if (!file) return -LINUX_EBADF;
    int result = -LINUX_EACCES;
    // Validate the exact open backing. For now only physically read-only backings keep
    // the validated bytes stable between this call and the subsequent mapping.
    if (host->immutable_code && host->immutable_code(guest_file_resource(file))) {
        KernelFileBytes bytes;
        result = kernel_file_load(file, &bytes);
        if (!result) {
            DarwinCodesignResult verified;
            const uint8_t *signer = kernel_darwin_state(task->process)->executable_signer;
            if (!darwin_codesign_verify_arm64_at(bytes.data, bytes.size, offset, &verified) ||
                memcmp(verified.signer, signer, sizeof(verified.signer)))
                result = -LINUX_EACCES;
            kernel_file_bytes_release(&bytes);
        }
    }
    guest_file_release(file);
    // Apple platform libraries (e.g. /usr/lib/libobjc-trampolines.dylib) and VMIA plugins
    // are signed by Apple/VMIA rather than the guest executable's third-party certificate;
    // delegate those to host F_CHECK_LV when same-signer verification does not match.
    if (result && host->validate_library)
        result = host->validate_library(memory, fd, address);
    return result;
}

static void darwin_syscall_stats_note(KernelTask *task, int64_t number, int64_t dur_ns) {
    int64_t period = linux_syscall_stats_period();
    if (!period || dur_ns < 0) return;
    enum { DSTATS_SLOTS = 64 };
    typedef struct {
        int32_t pid, tid;
        int64_t since;
        uint64_t total_calls, total_ns;
        int64_t nr[DSTATS_SLOTS];
        uint32_t count[DSTATS_SLOTS];
        uint64_t ns[DSTATS_SLOTS];
        uint64_t max_ns[DSTATS_SLOTS];
        unsigned used;
    } DarwinStats;
    static _Thread_local DarwinStats s;
    int32_t pid = task->process ? task->process->pid : 0;
    int32_t tid = task->tid;
    int64_t now = kernel_clock_monotonic_ns();
    if (s.pid != pid || s.tid != tid || !s.since) {
        memset(&s, 0, sizeof(s));
        s.pid = pid;
        s.tid = tid;
        s.since = now;
    }
    unsigned slot = s.used;
    for (unsigned i = 0; i < s.used; ++i) {
        if (s.nr[i] == number) { slot = i; break; }
    }
    if (slot == s.used) {
        if (s.used < DSTATS_SLOTS) {
            s.nr[slot] = number;
            ++s.used;
        } else {
            slot = DSTATS_SLOTS - 1;
            s.nr[slot] = 999999;
        }
    }
    ++s.count[slot];
    s.ns[slot] += (uint64_t)dur_ns;
    if ((uint64_t)dur_ns > s.max_ns[slot]) s.max_ns[slot] = (uint64_t)dur_ns;
    ++s.total_calls;
    s.total_ns += (uint64_t)dur_ns;
    if (now - s.since < period) return;
    char line[1024];
    int n = snprintf(line, sizeof(line), "darwin-syscalls: pid %d tid %d in %.2fs (%llu calls, %.1fms in syscalls):",
                     pid, tid, (double)(now - s.since) / 1e9, (unsigned long long)s.total_calls,
                     (double)s.total_ns / 1e6);
    unsigned shown[8];
    for (unsigned k = 0; k < 8 && k < s.used; ++k) {
        unsigned best = s.used;
        for (unsigned i = 0; i < s.used; ++i) {
            int taken = 0;
            for (unsigned j = 0; j < k; ++j) taken |= shown[j] == i;
            if (!taken && (best == s.used || s.ns[i] > s.ns[best])) best = i;
        }
        if (best == s.used) break;
        shown[k] = best;
        if (n > 0 && (size_t)n < sizeof(line))
            n += snprintf(line + n, sizeof(line) - (size_t)n, " nr=%lld(%u,%.1fms,max=%.1fms)",
                          (long long)s.nr[best], s.count[best], (double)s.ns[best] / 1e6,
                          (double)s.max_ns[best] / 1e6);
    }
    if (n > 0) {
        if ((size_t)n >= sizeof(line) - 1) n = (int)sizeof(line) - 2;
        line[n] = '\n';
        line[n + 1] = 0;
        fputs(line, stderr);
    }
    memset(&s, 0, sizeof(s));
    s.pid = pid;
    s.tid = tid;
    s.since = now;
}

static int64_t darwin_identitysvc(const DarwinHost *darwin, const uint64_t args[8]) {
    enum {
        KAUTH_EXTLOOKUP_REGISTER = 0,
        KAUTH_EXTLOOKUP_RESULT = 1,
        KAUTH_EXTLOOKUP_WORKER = 2,
        KAUTH_EXTLOOKUP_DEREGISTER = 4,
    };
    int opcode = (int)args[0];
    if (opcode == KAUTH_EXTLOOKUP_REGISTER || opcode == KAUTH_EXTLOOKUP_DEREGISTER) return 0;
    if (opcode & (KAUTH_EXTLOOKUP_WORKER | KAUTH_EXTLOOKUP_RESULT)) {
        if (!darwin->unlock_before_wait || !darwin->lock_after_wait) return -LINUX_EOPNOTSUPP;
        KernelThreadBlocker blocker;
        kernel_blocker_init(&blocker);
        kernel_darwin_wait_unlock(kernel_current, darwin);
        int status = kernel_blocker_wait_interruptible(&blocker, -1);
        kernel_darwin_wait_lock(kernel_current, darwin);
        kernel_blocker_destroy(&blocker);
        return status < 0 ? status : -LINUX_EINTR;
    }
    return -LINUX_EINVAL;
}

GuestSyscallResult kernel_darwin_syscall(KernelTask *task,
                                        const DarwinHost *darwin,
                                        int64_t number, const uint64_t args[8], uint64_t *tls,
                                        uint64_t *second_result, DarwinThreadStart *continuation) {
    int64_t stats_began = linux_syscall_stats_period() ? kernel_clock_monotonic_ns() : -1;
    const GuestMemory *memory = task->process->memory;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    GuestSyscall call = {0};
    memcpy(call.args, args, sizeof(call.args));
    GuestSyscallResult result = {.value = -LINUX_ENOSYS};
    // XNU zeroes uu_rval[1] (x1) before dispatching BSD syscalls; Mach traps and TSD preserve x1.
    if (second_result && number >= 0 && (uint64_t)number < UINT64_C(0x80000000)) *second_result = 0;
    // Do not commit a thread-only identity to the whole process or lose it
    // across a program replacement. These transitions require reverting first.
    if (kernel_darwin_thread(task)->has_thread_ids) {
        switch (number) {
        case 23: case 80: case 126: case 127: case 181: case 182: case 183: case 243:
            result.value = -LINUX_EPERM;
            return result;
        case 2: case 59: case 244:
            result.value = -LINUX_ENOTSUP;
            return result;
        }
    }
    if (number >= 301 && number <= 305) { // psynch mutex and condition variable
        result.value = darwin_psynch_validate(task, darwin, number, args);
        if (result.value) return result;
    }
    if (number == -47) {
        int fast_ret = 0;
        if (darwin_mach_rpc_try_fast(task, args, &fast_ret)) {
            result.value = fast_ret;
            if (stats_began >= 0)
                darwin_syscall_stats_note(task, number, kernel_clock_monotonic_ns() - stats_began);
            return result;
        }
    } else if (number == 478) {
        int64_t fast_ret = 0;
        if (darwin_workqueue_ctl_try_fast(task, args, &fast_ret)) {
            result.value = fast_ret;
            if (stats_began >= 0)
                darwin_syscall_stats_note(task, number, kernel_clock_monotonic_ns() - stats_began);
            return result;
        }
    }
    int locked = darwin_syscall_needs_abi_lock(number);
    int psynch_locked = darwin_syscall_needs_psynch_lock(number);
    if (locked || psynch_locked) darwin_abi_lock_ensure(state);
    if (locked) {
        kernel_mutex_lock(&state->abi_lock);
        kernel_darwin_thread(task)->abi_lock_held = 1;
    }
    if (psynch_locked) kernel_mutex_lock(&state->psynch_lock);
    switch (number) {
    case -16: // mach_port_allocate
        result.value = args[0] != DARWIN_TASK_SELF ? DARWIN_MACH_SEND_INVALID_DEST :
                       args[1] != 1 && args[1] != 3 ? DARWIN_KERN_NOT_SUPPORTED :
                       darwin_receive_port_create(memory, state, args[2], 0, 5, 0,
                                                  args[1] == 3 ? DARWIN_PORT_SET : DARWIN_PORT_RECEIVE);
        break;
    case -20: result.value = darwin_port_move_member(state, args); break;
    case -21: result.value = darwin_port_insert_send(state, args); break;
    case -22: case -23:
        result.value = darwin_port_set_member(state, args, number == -22);
        break;
    case -28: result.value = DARWIN_TASK_SELF; break;
    case -24: result.value = darwin_port_construct(task, call.args); break;
    case -25:
        result.value = darwin_port_destruct(state, darwin, args);
        if (!result.value && args[1] == kernel_darwin_thread(task)->special_reply_port) kernel_darwin_thread(task)->special_reply_port = 0;
        break;
    case -26: result.value = darwin_receive_port(state, 0, 5, 0); break;
    case -27: {
        uint32_t name = kernel_darwin_thread(task)->self_port ? kernel_darwin_thread(task)->self_port : DARWIN_THREAD_SELF;
        DarwinPort *port = darwin_thread_right(state, name);
        if (port && port->send_refs < UINT16_MAX) ++port->send_refs;
        result.value = port ? name : DARWIN_MACH_PORT_NULL;
        break;
    }
    case -29:
        result.value = DARWIN_MACH_PORT_NULL;
        if (state->host_refs < UINT16_MAX) {
            ++state->host_refs;
            result.value = DARWIN_HOST_SELF;
        }
        break;
    case -18:
        result.value = darwin_port_deallocate_name(task, darwin, args[0], (uint32_t)args[1]);
        break;
    case -19:
        result.value = darwin_iokit_port_mod_refs(task, darwin, call.args);
        if (!result.value && args[1] == kernel_darwin_thread(task)->special_reply_port && args[2] == 1)
            kernel_darwin_thread(task)->special_reply_port = 0;
        break;
    case -33: case -36: case -38:
        result.value = darwin_semaphore_trap(darwin, state, number, args);
        break;
    case -40:
        if (args[0] == DARWIN_TASK_SELF && (args[2] == 2 || args[2] == 5))
            kernel_darwin_poll_mach(task, darwin);
        result.value = darwin_port_get_attributes_trap(memory, state, args);
        break;
    case -41: case -42:
        result.value = darwin_port_guard(state, args, number == -41);
        break;
    case -43: result.value = darwin_activity_ids(task, darwin, args); break;
    case -44: case -45: { // task_name_for_pid, task_for_pid
        if (args[0] != DARWIN_TASK_SELF) { result.value = DARWIN_MACH_SEND_INVALID_DEST; break; }
        int32_t target_pid = (int32_t)args[1];
        if (target_pid == kernel_getpid(task)) {
            uint32_t self = DARWIN_TASK_SELF;
            result.value = guest_copy_out(memory, args[2], &self, sizeof(self)) ?
                DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
            break;
        }
        KernelProcessTable *table = kernel_cred_table(task->process);
        if (number == -45 || target_pid <= 0 || !table) {
            result.value = DARWIN_KERN_FAILURE;
            break;
        }
        KernelPidRecord rec;
        KernelDarwinRecord rec_darwin;
        if (kernel_ptable_darwin_pidinfo(table, task->process->pid, target_pid, 0, NULL, &rec, &rec_darwin)) {
            result.value = DARWIN_KERN_FAILURE;
            break;
        }
        DarwinPort *tp = darwin_task_send_right(state, DARWIN_PORT_TASK_NAME, target_pid, rec.identity);
        if (!tp) { result.value = DARWIN_KERN_NO_SPACE; break; }
        if (guest_copy_out(memory, args[2], &tp->name, sizeof(tp->name))) {
            darwin_task_send_rollback(state, tp);
            result.value = DARWIN_KERN_INVALID_ADDRESS;
            break;
        }
        result.value = DARWIN_KERN_SUCCESS;
        break;
    }
    case -46: { // pid_for_task
        int32_t pid = -1;
        if (args[0] == DARWIN_TASK_SELF) {
            pid = kernel_getpid(task);
        } else {
            const DarwinPort *tp = darwin_port(state, (uint32_t)args[0]);
            if (tp && tp->kind == DARWIN_PORT_TASK_NAME && tp->send_refs) pid = tp->watch_pid;
        }
        if (pid < 0) { result.value = DARWIN_KERN_FAILURE; break; }
        result.value = guest_copy_out(memory, args[1], &pid, sizeof(pid)) ?
            DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
        break;
    }
    case -47:
        result.value = darwin_mach_rpc(task, darwin, args);
        if (result.value == DARWIN_KERN_NOT_SUPPORTED && (args[1] & MACH_SEND)) {
            uint32_t destination = (uint32_t)args[3];
            const DarwinPort *port = darwin_port(state, destination);
            DarwinSendFailure *failure = args[1] & MACH_RECEIVE ? &state->unsupported_rpc : &state->unsupported_send;
            *failure = (DarwinSendFailure){
                args[1], failure->count + 1, destination, (uint32_t)(args[4] >> 32),
                port ? (int)port->kind : -1,
            };
        }
        break;
    case -51: { // macx_triggers
        enum { SWAP_COMPACT_ENABLE = 0x20 };
        const KernelCredentials *cred = kernel_task_cred(task);
        result.value = DARWIN_KERN_NOT_SUPPORTED;
        // In an external-root instance the host already pages the VMIA address space.
        // The guest can enable that backing policy without changing host swap settings.
        if (args[2] == SWAP_COMPACT_ENABLE && kernel_ptable_darwin_external_root(kernel_cred_table(task->process)))
            result.value = cred->euid || !kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN) ?
                DARWIN_KERN_PROTECTION_FAILURE : DARWIN_KERN_SUCCESS;
        break;
    }
    case -50:
        if (!kernel_darwin_receive_port(state, kernel_darwin_thread(task)->special_reply_port))
            kernel_darwin_thread(task)->special_reply_port = darwin_receive_port(state, 0, 1, 0);
        result.value = kernel_darwin_thread(task)->special_reply_port;
        break;
    case -59: // swtch_pri
    case -60: // swtch
    case -61: // thread_switch
        call.number = 124; // sched_yield
        break;
    case -70: result.value = darwin_task_voucher(memory, state, args); break;
    case -76: result.value = darwin_port_type(memory, state, args); break;
    case -77: result.value = darwin_port_request_notification(task, darwin, args); break;
    case -89: { // mach_timebase_info
        uint32_t timebase[2];
        if (!darwin->timebase || darwin->timebase(timebase)) {
            result.value = DARWIN_KERN_NOT_SUPPORTED;
        } else {
            result.value = guest_copy_out(memory, args[0], timebase, sizeof(timebase)) ?
                           DARWIN_KERN_INVALID_ADDRESS : DARWIN_KERN_SUCCESS;
        }
        break;
    }
    case -91: case -92: case -93: case -94: case -95:
        result.value = darwin_timer_trap(task, darwin, number, args);
        break;
    case -100: { // iokit_user_client_trap
        const DarwinPort *port = darwin_port(state, (uint32_t)args[0]);
        if (port && port->send_refs && port->kind == DARWIN_PORT_SERVICE && darwin->iokit_trap) {
            result.value = darwin->iokit_trap(port->endpoint, (uint32_t)args[1],
                                              args[2], args[3], args[4], args[5], args[6], args[7]);
        } else if (port && port->send_refs && port->kind == DARWIN_PORT_IOKIT &&
                   port->iokit_object == IO_SURFACE_CLIENT) {
            uint32_t trap_sel = (uint32_t)args[1];
            if (trap_sel == 6)
                result.value = darwin_shared_event_wait(task, (uint32_t)args[2], args[3], args[4]);
            else if (trap_sel == 7)
                result.value = darwin_shared_event_signal(task, darwin, (uint32_t)args[2], args[3]);
            else
                result.value = kernel_darwin_surface_trap(task, port->name, args);
        } else {
            result.value = DARWIN_IO_RETURN_NOT_PERMITTED;
        }
        break;
    }
    case -10: case -12: case -14: case -15:
        result.value = darwin_mach_vm(task, number, call.args);
        break;
    case 1: call.number = 94; break;           // exit
    case 3: case 396: call.number = 63; break; // read, read_nocancel
    case 4: case 397:                         // write, write_nocancel
    case 121: case 412:                       // writev, writev_nocancel
    case 154: case 415:                       // pwrite, pwrite_nocancel
        if (guest_file_guard_flags(guest_fd_file((task->process->files ? task->process->files->table : NULL), (int)args[0])) & GUEST_FD_GUARD_WRITE)
            result.value = -LINUX_EPERM;
        else {
            GuestFileDescription *wdesc = task->process->files ? guest_fd_file(task->process->files->table, (int)args[0]) : NULL;
            uint8_t prev_nosigpipe = task->suppress_sigpipe;
            if (guest_file_nosigpipe(wdesc)) task->suppress_sigpipe = 1;
            call.number = number == 4 || number == 397 ? 64 : number == 121 || number == 412 ? 66 : 68;
            result = kernel_darwin_linux_syscall(task, &call);
            task->suppress_sigpipe = prev_nosigpipe;
            call.number = 0;
            if (result.value > 0 && !result.exited) {
                darwin_charge_write(task, darwin, (int)args[0], (uint64_t)result.value);
                if ((int)args[0] == 2 && (number == 4 || number == 397 || number == 121 || number == 412)) {
                    const char *oslog = getenv("ELFRUN_OSLOG_STDERR");
                    if (oslog && *oslog && darwin && darwin->trace_stderr) {
                        if (number == 4 || number == 397) {
                            char buf[1024];
                            size_t n = (size_t)result.value < sizeof(buf) ? (size_t)result.value : sizeof(buf);
                            if (!guest_copy_in(task->process->memory, args[1], buf, n))
                                darwin->trace_stderr(buf, n);
                        } else {
                            struct { uint64_t base, len; } iov[16];
                            int cnt = (int)args[2];
                            if (cnt > 16) cnt = 16;
                            if (cnt > 0 && !guest_copy_in(task->process->memory, args[1], iov, (size_t)cnt * sizeof(iov[0]))) {
                                for (int i = 0; i < cnt; ++i) {
                                    char buf[1024];
                                    size_t n = iov[i].len < sizeof(buf) ? (size_t)iov[i].len : sizeof(buf);
                                    if (n && !guest_copy_in(task->process->memory, iov[i].base, buf, n))
                                        darwin->trace_stderr(buf, n);
                                }
                            }
                        }
                    }
                }
            }
        }
        break;
    case 111: case 410: // sigsuspend takes a mask value
        result.value = kernel_sigsuspend_mask(task, kernel_darwin_signal_mask((uint32_t)args[0], 0));
        darwin_wait_mask_end(task, result.value);
        kernel_lock_release(task);
        break;
    case 277: // open_extended
        result.value = darwin_open_extended(task, darwin, memory, args);
        break;
    case 5: case 398:                          // open, open_nocancel
        call.args[3] = call.args[2];
        call.args[2] = call.args[1];
        call.args[1] = call.args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        result.value = darwin_open(task, darwin, &call, 0, 0);
        call.number = 0;
        break;
    case 441: // guarded_open_np
    case 484: { // guarded_open_dprotected_np
        // The caller chooses the guarded operations. A database can protect
        // descriptor ownership without requiring a guard for every write.
        if (!(args[2] & GUEST_FD_GUARD_DUP) || (args[2] & ~(uint64_t)GUEST_FD_GUARD_ALL) ||
            !(args[3] & DARWIN_O_CLOEXEC)) {
            result.value = -LINUX_EINVAL;
            break;
        }
        uint64_t guard;
        result.value = guest_copy_in(memory, args[1], &guard, sizeof(guard));
        if (result.value) break;
        if (!guard) { result.value = -LINUX_EINVAL; break; }
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[1] = args[0];
        call.args[2] = args[3];
        call.args[3] = number == 484 ? args[6] : args[4];
        result.value = darwin_open(task, darwin, &call, guard, (unsigned)args[2]);
        break;
    }
    case 442: { // guarded_close_np
        uint64_t guard;
        result.value = guest_copy_in(memory, args[1], &guard, sizeof(guard));
        if (!result.value) darwin_kevent_detach(task, (int)args[0], &guard);
        if (!result.value) result.value = guest_fd_close_user((task->process->files ? task->process->files->table : NULL), (int)args[0], &guard);
        break;
    }
    case 443: { // guarded_kqueue_np
        uint64_t guard = 0;
        unsigned guard_flags = (unsigned)args[1];
        if (!args[0] || !guard_flags || (guard_flags & ~GUEST_FD_GUARD_ALL)) {
            result.value = -LINUX_EINVAL;
            break;
        }
        result.value = guest_copy_in(memory, args[0], &guard, sizeof(guard));
        if (result.value) break;
        if (!guard) { result.value = -LINUX_EINVAL; break; }
        GuestSyscall kq = {.number = 20, .args = {0x80000 /* O_CLOEXEC */}};
        result = kernel_darwin_linux_syscall(task, &kq);
        if (result.value >= 0) {
            GuestFdTable *table = task->process->files ? task->process->files->table : NULL;
            int gerr = guest_fd_change_guard(table, (int)result.value, 0, 0, 0, 1, guard, guard_flags, 0, NULL);
            if (gerr) {
                guest_fd_close(table, (int)result.value);
                result.value = gerr;
            }
        }
        break;
    }
    case 444: { // change_fdguard_np(fd, guard, guardflags, nguard, nguardflags, fdflagsp)
        GuestFdTable *table = task->process->files ? task->process->files->table : NULL;
        uint64_t old_guard = 0, new_guard = 0;
        int fdflags = 0;
        int has_old = args[1] != 0, has_new = args[3] != 0, has_fdflags = args[5] != 0;
        if (has_old && guest_copy_in(memory, args[1], &old_guard, sizeof(old_guard))) {
            result.value = -LINUX_EFAULT;
            break;
        }
        if (has_new && guest_copy_in(memory, args[3], &new_guard, sizeof(new_guard))) {
            result.value = -LINUX_EFAULT;
            break;
        }
        if (has_fdflags && guest_copy_in(memory, args[5], &fdflags, sizeof(fdflags))) {
            result.value = -LINUX_EFAULT;
            break;
        }
        result.value = guest_fd_change_guard(table, (int)args[0],
                                             has_old, old_guard, (unsigned)args[2],
                                             has_new, new_guard, (unsigned)args[4],
                                             has_fdflags, has_fdflags ? &fdflags : NULL);
        if (!result.value && has_fdflags && guest_copy_out(memory, args[5], &fdflags, sizeof(fdflags)))
            result.value = -LINUX_EFAULT;
        break;
    }
    case 485: case 486: case 487: { // guarded_write_np, guarded_pwrite_np, guarded_writev_np
        uint64_t guard;
        result.value = guest_copy_in(memory, args[1], &guard, sizeof(guard));
        if (result.value) break;
        const GuestFileDescription *file = guest_fd_file((task->process->files ? task->process->files->table : NULL), (int)args[0]);
        if (!file) { result.value = -LINUX_EBADF; break; }
        if ((guest_file_guard_flags(file) & GUEST_FD_GUARD_WRITE) && guest_file_guard(file) != guard) {
            result.value = -LINUX_EPERM;
            break;
        }
        call.args[0] = args[0];
        call.args[1] = args[2];
        call.args[2] = args[3];
        call.args[3] = args[4];
        call.number = number == 485 ? 64 : number == 486 ? 68 : 66;
        result = kernel_darwin_linux_syscall(task, &call);
        call.number = 0;
        if (result.value > 0 && !result.exited)
            darwin_charge_write(task, darwin, (int)args[0], (uint64_t)result.value);
        break;
    }
    case 458: result.value = darwin_coalition(task, args); break;
    case 459: result.value = darwin_coalition_info(task, args); break;
    case 532: result.value = darwin_coalition_ledger(task, args); break;
    case 446: { // proc_rlimit_control
        enum { DARWIN_RLIMIT_WAKEUPS_MONITOR = 1 };
        int32_t pid = (int32_t)args[0];
        // Darwin accepts this retired monitor request without changing the target.
        if ((pid == -1 || pid == kernel_getpid(task)) && (uint32_t)args[1] == DARWIN_RLIMIT_WAKEUPS_MONITOR)
            result.value = 0;
        break;
    }
    case 463: case 464:                        // openat, openat_nocancel
        if ((int)call.args[0] == DARWIN_AT_FDCWD) call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        result.value = darwin_open(task, darwin, &call, 0, 0);
        call.number = 0;
        break;
    case 2: // fork
        memset(call.args, 0, sizeof(call.args));
        call.args[0] = 17; // SIGCHLD in the common process table
        call.number = 220;
        break;
    case 42: { // pipe returns its read and write descriptors in x0 and x1
        Instance *instance = task->process->instance;
        // Without x1 (second_result NULL, as the unit tests call) the write end would be lost.
        if (!instance || !instance->fifos || !instance->objects || !second_result) break;
        int fds[2];
        const KernelCredentials *cred = kernel_task_cred(task);
        result.value = kernel_shared_pipe_create(instance, (task->process->files ? task->process->files->table : NULL), 0, cred->fsuid, cred->fsgid, fds);
        if (!result.value) {
            result.value = fds[0];
            *second_result = (uint64_t)fds[1];
        }
        break;
    }
    case 7: case 400: // wait4, wait4_nocancel
        if (args[2] & ~UINT64_C(0x13)) {
            result.value = -LINUX_EINVAL;
        } else {
            call.args[2] = (args[2] & 3) | ((args[2] & 0x10) >> 1);
            call.number = 260;
        }
        break;
    case 6: case 399: // close, close_nocancel
        darwin_kevent_detach(task, (int)args[0], NULL);
        call.number = 57;
        break;
    case 9: // link follows its source symbolic link
        call.args[3] = args[1];
        call.args[1] = args[0];
        call.args[0] = call.args[2] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[4] = KERNEL_AT_SYMLINK_FOLLOW;
        call.number = 37;
        break;
    case 471: { // linkat
        enum { DARWIN_AT_SYMLINK_FOLLOW = 0x40, DARWIN_AT_RESOLVE_BENEATH = 0x2000 };
        if ((uint32_t)args[4] & ~(uint32_t)(DARWIN_AT_SYMLINK_FOLLOW | DARWIN_AT_SYMLINK_NOFOLLOW_ANY | DARWIN_AT_RESOLVE_BENEATH)) {
            result.value = -LINUX_EINVAL;
            break;
        }
        if ((int)args[0] == DARWIN_AT_FDCWD) call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        if ((int)args[2] == DARWIN_AT_FDCWD) call.args[2] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[4] = ((uint32_t)args[4] & DARWIN_AT_SYMLINK_FOLLOW) ? KERNEL_AT_SYMLINK_FOLLOW : 0;
        call.number = 37;
        break;
    }
    case 10: case 137:                       // unlink, rmdir
        call.args[1] = args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[2] = number == 137 ? KERNEL_AT_REMOVEDIR : 0;
        call.number = 35;
        break;
    case 472: { // unlinkat
        enum { DARWIN_AT_RESOLVE_BENEATH = 0x2000, DARWIN_AT_NODELETEBUSY = 0x4000, DARWIN_AT_UNIQUE = 0x8000 };
        if (args[2] & ~(uint64_t)(DARWIN_AT_REMOVEDIR | DARWIN_AT_SYMLINK_NOFOLLOW_ANY |
                                  DARWIN_AT_RESOLVE_BENEATH | DARWIN_AT_NODELETEBUSY | DARWIN_AT_UNIQUE)) {
            result.value = -LINUX_EINVAL;
            break;
        }
        if ((int)args[0] == DARWIN_AT_FDCWD) call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[2] = args[2] & DARWIN_AT_REMOVEDIR ? KERNEL_AT_REMOVEDIR : 0;
        unsigned path_flags = args[2] & DARWIN_AT_SYMLINK_NOFOLLOW_ANY ? KERNEL_PATH_NO_SYMLINKS : 0;
        result.value = kernel_files_unlinkat(task->process->files, memory, call.args, path_flags);
        break;
    }
    case 120: case 411: call.number = 65; break; // readv, readv_nocancel
    case 540: case 542: call.number = 69; break; // preadv, preadv_nocancel
    case 541: case 543:                          // pwritev, pwritev_nocancel
        if (guest_file_guard_flags(guest_fd_file((task->process->files ? task->process->files->table : NULL), (int)args[0])) & GUEST_FD_GUARD_WRITE)
            result.value = -LINUX_EPERM;
        else
            call.number = 70;
        break;
    case 12: call.number = 49; break;          // chdir
    case 13: call.number = 50; break;          // fchdir
    case 61:                                  // chroot
        result.value = kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid)
            ? -LINUX_EPERM : kernel_files_chroot(task->process->files, memory, args[0]);
        break;
    case 15: // chmod
        call.args[2] = args[1];
        call.args[1] = args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 53;
        break;
    case 467: // fchmodat
        if (args[3] & ~(uint64_t)(DARWIN_AT_SYMLINK_NOFOLLOW | DARWIN_AT_SYMLINK_NOFOLLOW_ANY | 0x2000u)) {
            result.value = -LINUX_EINVAL;
            break;
        }
        if ((int)args[0] == DARWIN_AT_FDCWD) call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[3] = (args[3] & (DARWIN_AT_SYMLINK_NOFOLLOW | DARWIN_AT_SYMLINK_NOFOLLOW_ANY)) ? KERNEL_AT_SYMLINK_NOFOLLOW : 0;
        call.number = 452;
        break;
    case 282: case 283: // chmod_extended, fchmod_extended
        result.value = darwin_chmod_extended(task, memory, args, number == 283);
        break;
    case 123: call.number = 55; break;        // fchown
    case 124: call.number = 52; break;        // fchmod
    case 16: case 364: // chown, lchown
        call.args[3] = args[2];
        call.args[2] = args[1];
        call.args[1] = args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[4] = number == 364 ? KERNEL_AT_SYMLINK_NOFOLLOW : 0;
        call.number = 54;
        break;
    case 468: // fchownat
        if (args[4] & ~(uint64_t)(DARWIN_AT_SYMLINK_NOFOLLOW | DARWIN_AT_SYMLINK_NOFOLLOW_ANY | 0x2000u)) {
            result.value = -LINUX_EINVAL;
            break;
        }
        if ((int)args[0] == DARWIN_AT_FDCWD) call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[4] = (args[4] & (DARWIN_AT_SYMLINK_NOFOLLOW | DARWIN_AT_SYMLINK_NOFOLLOW_ANY)) ? KERNEL_AT_SYMLINK_NOFOLLOW : 0;
        call.number = 54;
        break;
    case 20: result.value = kernel_getpid(task); break;                     // getpid
    case 24: result.value = kernel_sys_getid(task, KERNEL_GETUID); break;   // getuid
    case 25: result.value = kernel_sys_getid(task, KERNEL_GETEUID); break;  // geteuid
    case 33: { // access
        uint64_t mode = 0;
        int mode_err = darwin_translate_access_mode(task, args[1], 0, &mode);
        if (mode_err) {
            result.value = mode_err;
            break;
        }
        call.args[2] = mode;
        call.args[1] = args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 48;
        break;
    }
    case 34: result.value = darwin_chflags_at(task, KERNEL_AT_FDCWD, args[0], (uint32_t)args[1], 0); break;
    case 35: result.value = darwin_fchflags(task, (int)args[0], (uint32_t)args[1]); break;
    case 37: { // kill
        unsigned signal = (uint32_t)args[1];
        result.value = signal >= 32 ? -LINUX_EINVAL : -LINUX_EOPNOTSUPP;
        if (signal >= 32 || !kernel_cred_table(task->process)) break;
        uint64_t linux_mask = signal ? kernel_darwin_signal_mask(UINT64_C(1) << (signal - 1), 0) : 0;
        if (!signal || linux_mask)
            result.value = kernel_kill(task, (int32_t)args[0], linux_mask ? __builtin_ctzll(linux_mask) + 1 : 0);
        break;
    }
    case 128: // rename
        call.args[3] = args[1];
        call.args[1] = args[0];
        call.args[0] = call.args[2] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 38;
        break;
    case 465: case 488: // renameat, renameatx_np
        if ((int)args[0] == DARWIN_AT_FDCWD) call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        if ((int)args[2] == DARWIN_AT_FDCWD) call.args[2] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        if (number == 488) {
            enum { DARWIN_RENAME_SWAP = 2, DARWIN_RENAME_EXCL = 4 };
            uint32_t flags = (uint32_t)args[4];
            if (flags & ~(uint32_t)(DARWIN_RENAME_SWAP | DARWIN_RENAME_EXCL)) {
                result.value = -LINUX_EOPNOTSUPP;
                break;
            }
            call.args[4] = (flags & DARWIN_RENAME_SWAP ? KERNEL_RENAME_EXCHANGE : 0) |
                           (flags & DARWIN_RENAME_EXCL ? KERNEL_RENAME_NOREPLACE : 0);
            call.number = 276;
        } else call.number = 38;
        break;
    case 39: call.number = 173; break;         // getppid
    case 41: call.number = 23; break;          // dup
    case 43: result.value = kernel_sys_getid(task, KERNEL_GETEGID); break;  // getegid
    case 46:
        kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
        result.value = darwin_sigaction(task, args);
        kernel_lock_release(task);
        break;
    case 48: case 329: result.value = darwin_sigprocmask(task, args); break;
    case 52: { // sigpending
        uint64_t pending = (kernel_signal_queue_pending(&task->pending) |
                            kernel_signal_queue_pending(&task->process->shared_pending)) & task->signal_mask;
        uint32_t dmask = (uint32_t)kernel_darwin_signal_mask(pending, 1);
        result.value = guest_copy_out(memory, args[0], &dmask, sizeof(dmask)) ? -LINUX_EFAULT : 0;
        break;
    }
    case 53: { // sigaltstack
        typedef struct { uint64_t ss_sp, ss_size; int32_t ss_flags, pad; } DarwinStackT;
        _Static_assert(sizeof(DarwinStackT) == 24, "Darwin stack_t ABI");
        DarwinStackT old = {
            .ss_sp = task->altstack.ss_sp,
            .ss_size = task->altstack.ss_size,
            .ss_flags = !task->altstack.ss_size ? 4 : task->altstack.ss_flags,
        };
        if (args[0]) {
            DarwinStackT upd;
            if (guest_copy_in(memory, args[0], &upd, sizeof(upd))) { result.value = -LINUX_EFAULT; break; }
            if (upd.ss_flags & ~4) { result.value = -LINUX_EINVAL; break; }
            if (upd.ss_flags & 4) {
                task->altstack = (LinuxStackT){0};
            } else {
                if (upd.ss_size < 32768) { result.value = -LINUX_ENOMEM; break; }
                task->altstack = (LinuxStackT){.ss_sp = upd.ss_sp, .ss_flags = 0, .ss_size = upd.ss_size};
            }
        }
        if (args[1] && guest_copy_out(memory, args[1], &old, sizeof(old))) result.value = -LINUX_EFAULT;
        else result.value = 0;
        break;
    }
    case 328: { // __pthread_kill
        int sig = (int)args[1];
        if (sig < 0 || sig > 31) { result.value = -LINUX_EINVAL; break; }
        int lsig = 0;
        if (sig) {
            uint64_t lmask = kernel_darwin_signal_mask(UINT64_C(1) << (unsigned)(sig - 1), 0);
            if (!lmask) { result.value = -LINUX_EINVAL; break; }
            lsig = __builtin_ctzll(lmask) + 1;
        }
        result.value = kernel_tkill(task, kernel_gettid(task), (uint64_t)lsig);
        break;
    }
    case 47: result.value = kernel_sys_getid(task, KERNEL_GETGID); break;   // getgid
    case 49: case 50: { // getlogin, setlogin
        char login[KERNEL_DARWIN_LOGIN_BYTES] = {0};
        int set = number == 50;
        if (set) {
            result.value = -LINUX_EPERM;
            const KernelCredentials *cred = kernel_task_cred(task);
            if (cred->euid || !kernel_cred_capable(cred, KERNEL_CAP_SYS_ADMIN)) break;
            result.value = guest_copy_string(memory, args[0], login, sizeof(login) - 1);
            if (result.value == -LINUX_ENAMETOOLONG) result.value = -LINUX_EINVAL;
            if (result.value) break;
        }
        result.value = kernel_ptable_darwin_login(kernel_cred_table(task->process), task->process->pid, login, set);
        if (!set && !result.value) {
            size_t length = args[1] > sizeof(login) ? sizeof(login) : (size_t)args[1];
            result.value = guest_copy_out(memory, args[0], login, length);
        }
        break;
    }
    case 54: result.value = darwin_ioctl(task, memory, args); break;
    case 57:                                 // symlink
        call.args[2] = args[1];
        call.args[1] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 36;
        break;
    case 278: { // umask_extended(newmask, xsecurity)
        int xerr = darwin_validate_xsecurity(memory, args[1]);
        if (xerr) result.value = xerr;
        else { call.args[0] = args[0]; call.number = 166; }
        break;
    }
    case 60: call.number = 166; break;         // umask
    case 82: call.number = 154; break;         // setpgid
    case 151: call.number = 155; break;        // getpgid
    case 117: call.number = 165; break;        // getrusage
    case 284: result.value = darwin_access_extended(task, memory, args); break;
    case 285: case 286: result.value = darwin_thread_ids(task, number == 285, args); break;
    case 310: call.number = 156; break;        // getsid
    case 187: call.number = 83; break;         // fdatasync
    case 240:                                  // listxattr
        if (!task->process->files) result.value = -LINUX_ENOSYS;
        else if (args[3] & ~(uint64_t)(1u | 8u | 16u | 32u)) result.value = -LINUX_EOPNOTSUPP;
        else {
            uint64_t req[6] = {args[0], args[1], args[2], 0, 0,
                               ((args[3] & 1u) ? KFILE_XATTR_LINK : KFILE_XATTR_PATH) | KFILE_XATTR_UNPREFIXED};
            result.value = kernel_files_operation(task->process->files, memory, KFILE_LISTXATTR, req);
        }
        break;
    case 241:                                  // flistxattr
        if (!task->process->files) result.value = -LINUX_ENOSYS;
        else if (args[3] & ~(uint64_t)(8u | 16u | 32u)) result.value = -LINUX_EOPNOTSUPP;
        else {
            uint64_t req[6] = {args[0], args[1], args[2], 0, 0, KFILE_XATTR_FD | KFILE_XATTR_UNPREFIXED};
            result.value = kernel_files_operation(task->process->files, memory, KFILE_LISTXATTR, req);
        }
        break;
    case 466: { // faccessat
        int fd = (int)args[0] == DARWIN_AT_FDCWD ? KERNEL_AT_FDCWD : (int)args[0];
        uint64_t lflags = 0;
        if (args[3] & 0x10) lflags |= 0x200; // AT_EACCESS
        if (args[3] & 0x20) lflags |= 0x100; // AT_SYMLINK_NOFOLLOW
        uint64_t mode = 0;
        int mode_err = darwin_translate_access_mode(task, args[2], (args[3] & 0x10) != 0, &mode);
        if (mode_err) {
            result.value = mode_err;
            break;
        }
        call = (GuestSyscall){.number = 439, .args = {(uint64_t)(int64_t)fd, args[1], mode, lflags}};
        break;
    }
    case 473: { // readlinkat
        int fd = (int)args[0] == DARWIN_AT_FDCWD ? KERNEL_AT_FDCWD : (int)args[0];
        call = (GuestSyscall){.number = 78, .args = {(uint64_t)(int64_t)fd, args[1], args[2], args[3]}};
        break;
    }
    case 27: case 28: case 29: case 30: case 31: case 32:
    case 97: case 98: case 104: case 105: case 106: case 118: case 133: case 134: case 135:
    case 401: case 402: case 403: case 404: case 409: case 413:
        result.value = darwin_socket_call(task, number, args);
        break;
    case 474: // symlinkat
        if ((int)args[1] == DARWIN_AT_FDCWD) call.args[1] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 36;
        break;
    case 58:                                 // readlink
        call.args[3] = call.args[2];
        call.args[2] = call.args[1];
        call.args[1] = call.args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 78;
        break;
    case 59: call.number = 221; break;         // execve
    case 73:                                   // munmap
        darwin_cache_backings_evict(task->process, call.args[0], call.args[1]);
        call.number = 215;
        break;
    case 74:                                   // mprotect (strip Darwin VM_PROT_COPY 0x10 on MAP_PRIVATE)
        call.args[2] &= ~(uint64_t)0x10;
        if (call.args[2] & 2) darwin_cache_backings_evict(task->process, call.args[0], call.args[1]);
        call.number = 226;
        break;
    case 36: result.value = 0; break;            // sync
    case 65: {                                   // msync
        uint64_t df = args[2];
        uint64_t lf = (df & 1u) | (df & 2u) | ((df & 0x10u) ? 4u : 0u);
        call.args[2] = lf;
        call.number = 227;
        break;
    }
    case 75: result.value = darwin_madvise(memory, args[0], args[1], (int)args[2]); break;
    case 78: result.value = mm_mincore_sparse(memory, args[0], args[1], args[2], 1, 0x80); break;
    case 95: case 408: call.number = 82; break; // fsync, fsync_nocancel
    case 131: call.number = 32; break;          // flock
    case 81:                                 // getpgrp
        call.args[0] = 0;
        call.number = 155;                   // getpgid(0)
        break;
    case 96: case 100: result.value = darwin_priority(task, args, number == 96); break;
    case 90:                                 // dup2
        if ((int)call.args[0] == (int)call.args[1]) {
            result.value = guest_fd_get_flags((task->process->files ? task->process->files->table : NULL), (int)call.args[0]);
            if (result.value >= 0) result.value = (int)call.args[0];
        } else {
            GuestFdTable *files = kernel_process_fds(task->process);
            const GuestFileDescription *source = guest_fd_file(files, (int)args[0]);
            if (source && !(guest_file_guard_flags(source) & GUEST_FD_GUARD_DUP) &&
                args[1] < (uint64_t)guest_fd_soft_limit(files))
                darwin_kevent_detach(task, (int)args[1], NULL);
            call.args[2] = 0;
            call.number = 24;                // dup3
        }
        break;
    case 92: case 406:                        // fcntl, fcntl_nocancel
        if (call.args[1] == DARWIN_F_GETPATH || call.args[1] == 102 /* F_GETPATH_NOFIRMLINK */) {
            result.value = darwin_getpath(task, memory, call.args);
        } else if ((call.args[1] == DARWIN_F_ADDFILESIGS_RETURN || call.args[1] == 83 /* F_ADDFILESIGS_FOR_DYLD_SIM */ ||
                    call.args[1] == 61 /* F_ADDFILESIGS */) &&
                   darwin->register_signature) {
            result.value = darwin->register_signature(memory, (int)call.args[0], call.args[2]);
        } else if (call.args[1] == DARWIN_F_CHECK_LV) {
            result.value = darwin_validate_guest_library(task, darwin, (int)call.args[0], call.args[2]);
        } else if (call.args[1] == 3) {        // F_GETFL
            result.value = darwin_file_status(task, &call);
            call.number = 0;
        } else if (call.args[1] == 4) {        // F_SETFL
            uint64_t df = call.args[2];
            uint64_t lf = ((df & 0x4) ? 0x800u : 0u) | ((df & 0x8) ? 0x400u : 0u);
            call.args[2] = lf;
            call.number = 25;
        } else if (call.args[1] == 67) {       // F_DUPFD_CLOEXEC
            call.args[1] = 1030;
            call.number = 25;
        } else if (call.args[1] == 51 || call.args[1] == 85) { // F_FULLFSYNC, F_BARRIERFSYNC
            call.number = 82;
        } else if (call.args[1] == 63) {       // F_GETPROTECTIONCLASS
            int64_t f = guest_fd_get_flags((task->process->files ? task->process->files->table : NULL), (int)call.args[0]);
            result.value = f < 0 ? f : 4;      // PROTECTION_CLASS_D
        } else if (call.args[1] == 73 || call.args[1] == 74) { // F_SETNOSIGPIPE, F_GETNOSIGPIPE
            GuestFdTable *table = task->process->files ? task->process->files->table : NULL;
            GuestFileDescription *fd_desc = table ? guest_fd_file(table, (int)call.args[0]) : NULL;
            if (!fd_desc) result.value = -LINUX_EBADF;
            else if (call.args[1] == 73) {
                guest_file_set_nosigpipe(fd_desc, call.args[2] != 0);
                result.value = 0;
            } else {
                result.value = guest_file_nosigpipe(fd_desc) ? 1 : 0;
            }
        } else if (call.args[1] == 42 || call.args[1] == 44 || call.args[1] == 45 || call.args[1] == 48 ||
                   call.args[1] == 64 || call.args[1] == 76 || call.args[1] == 101) {
            // F_PREALLOCATE, F_RDADVISE, F_RDAHEAD, F_NOCACHE, F_SETPROTECTIONCLASS, F_SINGLE_WRITER, F_SPECULATIVE_READ
            int64_t f = guest_fd_get_flags((task->process->files ? task->process->files->table : NULL), (int)call.args[0]);
            result.value = f < 0 ? f : 0;
        } else if (call.args[1] == 7 || call.args[1] == 8 || call.args[1] == 9 || call.args[1] == 10 ||
                   call.args[1] == 90 || call.args[1] == 91 || call.args[1] == 92 || call.args[1] == 93) {
            // F_GETLK(7), F_SETLK(8), F_SETLKW(9), F_SETLKWTIMEOUT(10),
            // F_OFD_SETLK(90), F_OFD_SETLKW(91), F_OFD_GETLK(92), F_OFD_SETLKWTIMEOUT(93)
            typedef struct {
                int64_t l_start, l_len;
                int32_t l_pid;
                int16_t l_type, l_whence;
            } DarwinFlock;
            _Static_assert(sizeof(DarwinFlock) == 24, "Darwin struct flock");
            DarwinFlock dfl;
            if (guest_copy_in(memory, call.args[2], &dfl, sizeof(dfl))) {
                result.value = -LINUX_EFAULT;
            } else {
                int16_t ltype = -1;
                if (dfl.l_type == 1) ltype = LINUX_F_RDLCK;      // Darwin F_RDLCK
                else if (dfl.l_type == 2) ltype = LINUX_F_UNLCK; // Darwin F_UNLCK
                else if (dfl.l_type == 3) ltype = LINUX_F_WRLCK; // Darwin F_WRLCK
                int lcmd = LINUX_F_GETLK;
                if (call.args[1] == 7) lcmd = LINUX_F_GETLK;
                else if (call.args[1] == 8) lcmd = LINUX_F_SETLK;
                else if (call.args[1] == 9 || call.args[1] == 10) lcmd = LINUX_F_SETLKW;
                else if (call.args[1] == 90) lcmd = LINUX_F_OFD_SETLK;
                else if (call.args[1] == 91 || call.args[1] == 93) lcmd = LINUX_F_OFD_SETLKW;
                else if (call.args[1] == 92) lcmd = LINUX_F_OFD_GETLK;
                LinuxFlock lfl = {
                    .type = ltype, .whence = dfl.l_whence,
                    .start = dfl.l_start, .len = dfl.l_len, .pid = dfl.l_pid,
                };
                int64_t rc = kernel_files_fcntl_lock(task->process->files, (int)call.args[0], lcmd, &lfl);
                if (!rc && (call.args[1] == 7 || call.args[1] == 92)) {
                    dfl.l_start = lfl.start;
                    dfl.l_len = lfl.len;
                    dfl.l_pid = lfl.pid;
                    dfl.l_whence = lfl.whence;
                    dfl.l_type = lfl.type == LINUX_F_RDLCK ? 1 : (lfl.type == LINUX_F_WRLCK ? 3 : 2);
                    if (guest_copy_out(memory, call.args[2], &dfl, sizeof(dfl))) rc = -LINUX_EFAULT;
                }
                result.value = rc;
            }
        } else if (call.args[1] <= 2) {        // F_DUPFD, F_GETFD, F_SETFD
            call.number = 25;
        }
        break;
    case 116: { // gettimeofday(tp, tzp, mach_absolute_time)
        if (args[0]) {
            int64_t ns = kernel_clock_realtime_ns();
            struct { int64_t sec; int32_t usec; int32_t pad; } tv = {
                ns / 1000000000LL, (int32_t)((ns % 1000000000LL) / 1000LL), 0,
            };
            if (guest_copy_out(memory, args[0], &tv, sizeof(tv))) { result.value = -LINUX_EFAULT; break; }
        }
        if (args[1]) {
            int32_t tz[2] = {0, 0};
            if (guest_copy_out(memory, args[1], tz, sizeof(tz))) { result.value = -LINUX_EFAULT; break; }
        }
        if (args[2]) {
            uint64_t ticks = darwin && darwin->absolute_ticks ? darwin->absolute_ticks() : (uint64_t)kernel_clock_monotonic_ns();
            if (guest_copy_out(memory, args[2], &ticks, sizeof(ticks))) { result.value = -LINUX_EFAULT; break; }
        }
        result.value = 0;
        break;
    }
    case 126: call.number = 145; break; // setreuid
    case 127: call.number = 143; break; // setregid
    case 291: case 292: // mkfifo_extended, mkdir_extended
        result.value = darwin_mk_extended(task, memory, args, number == 292);
        break;
    case 132: // mkfifo
        call.args[2] = UINT32_C(0010000) | ((uint32_t)args[1] & 07777);
        call.args[1] = args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[3] = 0;
        call.number = 33;
        break;
    case 136: // mkdir
        call.args[2] = args[1];
        call.args[1] = args[0];
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 34;
        break;
    case 138: case 139: // utimes, futimes
        result.value = darwin_utimes(task, memory, args[0], args[1], number == 139);
        break;
    case 475: // mkdirat
        if ((int)args[0] == DARWIN_AT_FDCWD) call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.number = 34;
        break;
    case 142: { // gethostuuid
        const KernelDarwinDevices *dev = kernel_darwin_devices(task->process->instance);
        const KernelDarwinIdentity *id = darwin_device_identity(dev);
        result.value = guest_copy_out(memory, args[0], id->platform, sizeof(id->platform)) ? -LINUX_EFAULT : 0;
        break;
    }
    case 147: // setsid has no arguments
        call.args[0] = call.args[1] = 0;
        call.number = 157;
        break;
    case 153: case 414: call.number = 67; break; // pread, pread_nocancel
    case 23: call.number = 146; break; // setuid
    case 79: call.number = 158; break; // getgroups
    case 80: case 243: call.number = 159; break; // setgroups, initgroups
    case 181: call.number = 144; break; // setgid
    case 182: case 183: // setegid, seteuid
        result.value = darwin_set_effective_id(task, number == 182 ? KERNEL_GID_MAP : KERNEL_UID_MAP, (uint32_t)args[0]);
        break;
    case 169: case 170: result.value = darwin_csops(task, args, number == 170); break;
    case 178: case 179: case 180: // kdebug_trace_string, kdebug_trace64, kdebug_trace
        result.value = 0;
        break;
    case 184: // sigreturn(ucontext_t *uctx, int infostyle)
        if (!task->regs) {
            result.value = -LINUX_ENOSYS;
        } else {
            kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
            result.value = kernel_darwin_sigreturn(task, task->regs, args[0]);
            kernel_lock_release(task);
        }
        break;
    case 186: { // thread_selfcounts
        if (args[1] && args[2] >= 16) {
            uint64_t zeros[2] = {0, 0};
            result.value = guest_copy_out(memory, args[1], zeros, sizeof(zeros)) ? -LINUX_EFAULT : 0;
        } else {
            result.value = 0;
        }
        break;
    }
    case 191: case 192: { // pathconf, fpathconf
        int name = (int)args[1];
        switch (name) {
        case 1: result.value = 32767; break;  // _PC_LINK_MAX
        case 4: result.value = 255; break;    // _PC_NAME_MAX
        case 5: result.value = 1024; break;   // _PC_PATH_MAX
        case 6: result.value = 512; break;    // _PC_PIPE_BUF
        case 7: result.value = 1; break;      // _PC_CHOWN_RESTRICTED
        case 8: result.value = 1; break;      // _PC_NO_TRUNC
        case 11: result.value = 0; break;     // _PC_CASE_SENSITIVE
        case 12: result.value = 1; break;     // _PC_CASE_PRESERVING
        case 24: result.value = 1024; break;  // _PC_SYMLINK_MAX
        default: result.value = 0; break;
        }
        break;
    }
    case 203: case 204: case 324: case 325: // mlock, munlock, mlockall, munlockall
        result.value = 0;
        break;
    case 216: { // open_dprotected_np(path, flags, class, dpflags, mode)
        call.args[0] = (uint64_t)(int64_t)KERNEL_AT_FDCWD;
        call.args[1] = args[0];
        call.args[2] = args[1];
        call.args[3] = args[4];
        result.value = darwin_open(task, darwin, &call, 0, 0);
        call.number = 0;
        break;
    }
    case 217: // fsgetpath_ext
        result.value = -LINUX_ENOENT;
        break;
    case 218: { // openat_dprotected_np(fd, path, flags, class, dpflags, mode)
        call.args[0] = (int)args[0] == DARWIN_AT_FDCWD ? (uint64_t)(int64_t)KERNEL_AT_FDCWD : args[0];
        call.args[1] = args[1];
        call.args[2] = args[2];
        call.args[3] = args[5];
        result.value = darwin_open(task, darwin, &call, 0, 0);
        call.number = 0;
        break;
    }
    case 323: // process_policy
    case 354: // setauid
        result.value = 0;
        break;
    case 332: { // __pthread_markcancel(int thread_port)
        uint32_t port_name = (uint32_t)args[0];
        if (!port_name || port_name == DARWIN_THREAD_SELF || port_name == kernel_darwin_thread(task)->self_port) {
            kernel_darwin_thread(task)->cancel_state |= 1u;
        } else {
            for (KernelTask *t = task->process->tasks; t; t = t->next_task) {
                if (kernel_darwin_thread(t)->self_port == port_name) {
                    kernel_darwin_thread(t)->cancel_state |= 1u;
                    break;
                }
            }
        }
        result.value = 0;
        break;
    }
    case 333: { // __pthread_canceled(int action)
        int action = (int)args[0];
        if (action == 0) { // check canceled
            result.value = ((kernel_darwin_thread(task)->cancel_state & 1u) && !(kernel_darwin_thread(task)->cancel_state & 2u))
                               ? 0 : -LINUX_EINVAL;
        } else if (action == 1) { // ENABLE
            kernel_darwin_thread(task)->cancel_state &= ~2u;
            result.value = 0;
        } else if (action == 2) { // DISABLE
            kernel_darwin_thread(task)->cancel_state |= 2u;
            result.value = 0;
        } else if (action == 3) { // DISABLE and check
            int was = (kernel_darwin_thread(task)->cancel_state & 1u) != 0;
            kernel_darwin_thread(task)->cancel_state |= 2u;
            result.value = was ? 0 : -LINUX_EINVAL;
        } else {
            result.value = -LINUX_EINVAL;
        }
        break;
    }
    case 194: case 195:                       // getrlimit, setrlimit
        result.value = darwin_resource_limit(task, &call, number == 195);
        call.number = 0;
        break;
    case 197: result.value = darwin_mmap(task, &call); break;
    case 199: call.number = 62; break;         // lseek
    case 200: call.number = 45; break;         // truncate
    case 201: call.number = 46; break;         // ftruncate
    case 202: case 274: result.value = darwin_sysctl(task, darwin, call.args, number == 274); break;
    case 220: result.value = darwin_getattrlist(task, darwin, memory, args); break;
    case 221:
        result.value = args[0] ? darwin_setattrlist(task, memory, KERNEL_AT_FDCWD, args[0], args + 1) : -LINUX_EFAULT;
        break;
    case 228: result.value = darwin_fgetattrlist(task, darwin, memory, args); break;
    case 229: result.value = darwin_setattrlist(task, memory, (int)args[0], 0, args + 1); break;
    case 234: case 235: // getxattr, fgetxattr
        result.value = darwin_xattr(task, memory, args, KFILE_GETXATTR, number == 235);
        break;
    case 236: case 237: // setxattr, fsetxattr
        result.value = darwin_xattr(task, memory, args, KFILE_SETXATTR, number == 237);
        break;
    case 238: case 239: // removexattr, fremovexattr
        result.value = darwin_xattr(task, memory, args, KFILE_REMOVEXATTR, number == 239);
        break;
    case 447: { // connectx(fd, endpoints, associd, flags, iov, iovcnt, len, connid)
        struct {
            uint32_t srcif, pad0;
            uint64_t srcaddr;
            uint32_t srcaddrlen, pad1;
            uint64_t dstaddr;
            uint32_t dstaddrlen, pad2;
        } ep;
        if (!args[1] || guest_copy_in(memory, args[1], &ep, sizeof(ep))) {
            result.value = -LINUX_EFAULT;
            break;
        }
        if (ep.srcaddr && ep.srcaddrlen) {
            uint64_t bargs[8] = {args[0], ep.srcaddr, ep.srcaddrlen};
            (void)darwin_socket_call(task, 104, bargs);
        }
        uint64_t cargs[8] = {args[0], ep.dstaddr, ep.dstaddrlen};
        result.value = darwin_socket_call(task, 98, cargs);
        uint64_t written = 0;
        if (result.value == 0 && args[4] && args[5]) {
            GuestSyscall wcall = {.number = 66, .args = {args[0], args[4], args[5]}};
            int64_t wn = kernel_darwin_linux_syscall(task, &wcall).value;
            if (wn > 0) written = (uint64_t)wn;
        }
        if (args[6]) (void)guest_copy_out(memory, args[6], &written, sizeof(written));
        if (args[7]) {
            uint32_t cid = 1;
            (void)guest_copy_out(memory, args[7], &cid, sizeof(cid));
        }
        break;
    }
    case 448: // disconnectx
        result.value = 0;
        break;
    case 460: // necp_match_policy
        result.value = 0;
        break;
    case 501: // necp_open
        result.value = darwin_necp_open(task->process->files, 1);
        break;
    case 502: // necp_client_action
        result.value = darwin_necp_client_action(task, darwin, memory, args);
        break;
    case 524: { // setattrlistat
        if (!args[1]) {
            result.value = -LINUX_EFAULT;
            break;
        }
        int fd = (int)args[0] == DARWIN_AT_FDCWD ? KERNEL_AT_FDCWD : (int)args[0];
        result.value = darwin_setattrlist(task, memory, fd, args[1], args + 2);
        break;
    }
    case 244: {
#ifdef __ANDROID__
        // Before spawning a new process on Android, proactively reap clean idle-exit XPC daemons
        // and background/suspended RunningBoard-managed processes via kernel-privileged SIGKILL,
        // and wait briefly for evicted host processes to exit so burst spawns never overlap past
        // Android's max_phantom_processes=32 cliff.
        KernelProcessTable *spawn_ptable = kernel_cred_table(task->process);
        if (spawn_ptable) {
            uint64_t spawn_now_ns = (uint64_t)kernel_clock_monotonic_ns();
            int32_t victims[8];
            int victim_n = 0;
            for (int i = 0; i < 8; ++i) {
                int32_t victim = kernel_ptable_darwin_pick_jetsam_victim(
                    spawn_ptable, task->process->pid, 0, 28u, spawn_now_ns);
                if (victim <= 0) break;
                if (kernel_process_jetsam_kill(task, victim) == 0)
                    victims[victim_n++] = victim;
            }
            if (victim_n > 0) {
                KernelThreadBlocker wait_b;
                kernel_blocker_init(&wait_b);
                int64_t wait_until = (int64_t)spawn_now_ns + 150000000LL;
                for (;;) {
                    int still_alive = 0;
                    for (int k = 0; k < victim_n; ++k) {
                        KernelPidRecord vrec;
                        if (kernel_ptable_get(spawn_ptable, victims[k], &vrec) == 0 &&
                            vrec.state != KERNEL_PID_ZOMBIE && !(vrec.flags & KERNEL_PID_HOST_GONE)) {
                            still_alive = 1;
                            break;
                        }
                    }
                    int64_t cur_ns = kernel_clock_monotonic_ns();
                    if (!still_alive || cur_ns >= wait_until) break;
                    int64_t step_ns = cur_ns + 2000000LL;
                    if (step_ns > wait_until) step_ns = wait_until;
                    kernel_blocker_reset(&wait_b);
                    (void)kernel_blocker_wait_control(&wait_b, step_ns);
                }
                kernel_blocker_destroy(&wait_b);
            }
        }
#endif
        result.value = darwin_spawn(task, darwin, args);
        break;
    }
    case 251: case 254: case 255: case 256: // System V semaphores
        result.value = darwin_sysv_ipc(task, KERNEL_DARWIN_SYSV_SEM);
        break;
    case 252: case 258: case 259: case 260: case 261: // System V message queues
        result.value = darwin_sysv_ipc(task, KERNEL_DARWIN_SYSV_MSG);
        break;
    case 253: case 262: case 263: case 264: case 265: // System V shared memory
        result.value = darwin_sysv_ipc(task, KERNEL_DARWIN_SYSV_SHM);
        break;
    case 266: case 267: result.value = darwin_shm(task, args, number == 267); break;
    case 242: case 245: // fsctl, ffsctl
        result.value = darwin_fsctl(task, darwin, args, number == 245);
        break;
    case 26: result.value = args[0] == 31 ? 0 : -LINUX_ENOSYS; break; // ptrace (PT_DENY_ATTACH)
    case 293: result.value = darwin_identitysvc(darwin, args); break; // identitysvc
    case 294: // shared_region_check_np
        // dyld has finished page-in linking. This backend does not offer that operation.
        if (call.args[0] == UINT64_MAX) result.value = 0;
        else if (!state->shared_cache_base) result.value = -LINUX_ENOMEM;
        else if (!call.args[0]) result.value = -LINUX_ENOTSUP;
        else result.value = guest_copy_out(memory, call.args[0], &state->shared_cache_base, sizeof(state->shared_cache_base));
        break;
    case 297: case 298: case 299: case 300: case 306: case 307: case 308: case 309:
        result.value = darwin_rwlock_op(task, darwin, number, args);
        break;
    case 301: case 302: result.value = darwin_mutex_wait_or_drop(task, darwin, args, number == 302); break;
    case 303: case 304: result.value = darwin_cond_signal(task, args, number == 303); break;
    case 305: result.value = darwin_cond_wait(task, darwin, args); break;
    case 312: result.value = darwin_cond_clrprepost(task, args); break; // psynch_cvclrprepost
    case 322: result.value = darwin_iopolicy(task, args); break;
    case 327: { // issetugid
        const KernelCredentials *cred = kernel_task_cred(task);
        result.value = task->secure_exec || cred->uid != cred->euid || cred->gid != cred->egid;
        break;
    }
    case 536: // shared_region_map_and_slide_2_np
        if (darwin->map_shared_cache)
            result.value = darwin_map_shared_cache(task, darwin, call.args);
        break;
    case 336: result.value = darwin_proc_info(task, call.args); break;
    case 545: { // proc_info_extended_id(callnum, pid, flavor, flags, ext_id, arg, buffer, buffersize)
        enum { PIF_COMPARE_IDVERSION = 1u };
        if (args[3] & PIF_COMPARE_IDVERSION) {
            KernelProcessTable *ptable = kernel_cred_table(task->process);
            if (!args[1] || args[1] > INT32_MAX ||
                darwin_process_version(ptable, (int32_t)args[1]) != (uint32_t)args[4]) {
                result.value = -LINUX_ESRCH;
                break;
            }
        }
        uint64_t mapped[6] = {args[0], args[1], args[2], args[5], args[6], args[7]};
        result.value = darwin_proc_info(task, mapped);
        break;
    }
    case 338: case 339: case 340: case 469: case 470:
        result.value = darwin_stat(task, memory, call.args, number);
        break;
    case 341: case 342: case 343: // stat64_extended, lstat64_extended, fstat64_extended
        result.value = darwin_stat_extended(task, memory, args, number);
        break;
    case 344: result.value = darwin_getdirentries64(task, memory, args); break;
    case 461: result.value = darwin_getattrlistbulk(task, memory, args); break;
    case 345: result.value = darwin_statfs(task, memory, args[0], args[1]); break;
    case 346: result.value = darwin_fstatfs(task, memory, (int)args[0], args[1]); break;
    case 347: result.value = darwin_getfsstat(task, memory, args); break;
    case 351: result.value = darwin_auditon(task, darwin, args); break;
    case 353: {
        DarwinAuditInfo info = darwin_audit_info(task);
        result.value = guest_copy_out(memory, args[0], &info.uid, sizeof(info.uid));
        break;
    }
    case 357: {
        DarwinAuditInfo info = darwin_audit_query(task, darwin);
        size_t length = (uint32_t)args[1];
        if (length > sizeof(info)) length = sizeof(info);
        result.value = length ? guest_copy_out(memory, args[0], &info, length) : 0;
        break;
    }
    case 358: result.value = darwin_set_audit_info(task, args[0], args[1]); break;
    case 331: result.value = 0; break; // __disable_threadsignal
    case 334: case 423: result.value = darwin_semwait_signal(darwin, state, args); break;
    case 427: result.value = darwin_fsgetpath(task, darwin, args); break;
    case 428: // audit_session_self
        result.value = DARWIN_MACH_PORT_NULL;
        if (state->audit_refs < UINT16_MAX) {
            ++state->audit_refs;
            result.value = DARWIN_AUDIT_SESSION;
        }
        break;
    case 429: { // audit_session_join(mach_port_name_t port)
        uint32_t port_name = (uint32_t)args[0];
        if (port_name == DARWIN_AUDIT_SESSION && state->audit_refs) {
            result.value = darwin_audit_info(task).session;
        } else {
            DarwinPort *ap = darwin_port(state, port_name);
            if (!ap || ap->kind != DARWIN_PORT_AUDIT_SESSION || !ap->send_refs) {
                result.value = -LINUX_EINVAL;
            } else {
                DarwinAuditInfo info = darwin_audit_info(task);
                info.session = ap->watch_pid;
                darwin_audit_sync_initial_flag(&info);
                kernel_darwin_state(task->process)->audit = info;
                result.value = info.session;
            }
        }
        break;
    }
    case 430: result.value = darwin_fileport_makeport(task, args); break;
    case 431: result.value = darwin_fileport_makefd(task, args); break;
    case 432: { // audit_session_port(au_asid_t asid, mach_port_name_t *portname)
        int32_t asid = (int32_t)args[0];
        if (asid < 100000 || !args[1]) { result.value = -LINUX_EINVAL; break; }
        uint32_t name = darwin_receive_port(state, 0, 0, 0);
        if (!name) { result.value = -LINUX_ENOMEM; break; }
        DarwinPort *ap = darwin_port(state, name);
        ap->kind = DARWIN_PORT_AUDIT_SESSION;
        ap->watch_pid = asid;
        ap->send_refs = 1;
        if (guest_copy_out(memory, args[1], &name, sizeof(name))) {
            darwin_port_clear(state, ap);
            result.value = -LINUX_EFAULT;
        } else {
            result.value = 0;
        }
        break;
    }
    case 361: { // bsdthread_terminate
        DarwinAbiThread *thread = kernel_darwin_thread(task);
        result.value = -LINUX_EINVAL;
        if (args[2] && args[2] != thread->self_port && args[2] != DARWIN_THREAD_SELF) break;
        // dispatch_main may exit the initial pthread while its workqueue keeps the process alive.
        // Its stack is part of the program's address space and can still hold pthread metadata.
        if (thread->self_port && args[0] && args[1]) {
            GuestSyscall unmap = {.number = 215, .args = {args[0], args[1]}};
            kernel_darwin_linux_syscall(task, &unmap);
        }
        uint64_t signal[8] = {args[3]};
        if (args[3]) darwin_semaphore_trap(darwin, state, -33, signal);
        DarwinPort *reply = kernel_darwin_receive_port(state, thread->special_reply_port);
        if (reply) {
            darwin_mach_clear(state, darwin, reply);
            darwin_port_clear(state, reply);
        }
        kernel_darwin_workqueue_thread_exit(task, darwin);
        kernel_darwin_discard_thread_port(state, thread->self_port);
        result = (GuestSyscallResult){.exited = GUEST_EXIT_THREAD};
        break;
    }
    case 372: result.value = kernel_gettid(task); break;
    case 381: result.value = darwin_mac_syscall(task, darwin, args); break;
    case 93: case 407: result.value = darwin_select(task, args, 0); break; // select, select_nocancel
    case 394: case 395: result.value = darwin_select(task, args, 1); break; // pselect, pselect_nocancel
    case 230: case 417: result.value = darwin_poll(task, args); break; // poll, poll_nocancel
    case 362: call = (GuestSyscall){.number = 20, .args = {0}}; break; // kqueue -> epoll_create1(0)
    case 363: case 369: result.value = darwin_kevent(task, darwin, args, number == 369); break; // kevent, kevent64
    case 360: case 366: case 367: case 368: case 374: case 375: case 478: case 530:
        result.value = kernel_darwin_workqueue(task, darwin, number, args, continuation);
        break;
    case 373: { // ledger
        uint32_t cmd = (uint32_t)args[0];
        if (cmd == 0 && args[2]) { // LEDGER_INFO
            uint8_t zero[56] = {0};
            result.value = guest_copy_out(memory, args[2], zero, sizeof(zero)) ? -LINUX_EFAULT : 0;
        } else if ((cmd == 1 || cmd == 2) && args[3]) { // LEDGER_ENTRY_INFO, LEDGER_TEMPLATE_INFO
            int64_t zero = 0;
            result.value = guest_copy_out(memory, args[3], &zero, sizeof(zero)) ? -LINUX_EFAULT : 0;
        } else {
            result.value = 0;
        }
        break;
    }
    case 433: case 434: { // pid_suspend / pid_resume
        int32_t target = (int32_t)args[0];
        KernelProcessTable *ptable = kernel_cred_table(task->process);
        if (target <= 0) {
            result.value = -LINUX_EINVAL;
        } else {
            int suspending = (number == 433);
            uint64_t now_ns = (uint64_t)kernel_clock_monotonic_ns();
            result.value = kernel_ptable_darwin_set_suspended(ptable, task->process->pid, target, suspending, now_ns);
#ifdef __ANDROID__
            // Android 12+ enforces max_phantom_processes=32 on unrooted devices.
            // Reap oldest idle-exit XPC daemons and RunningBoard-managed suspended processes
            // so core daemons & foreground apps stay well below Android's phantom killer cliff.
            if (suspending && result.value == 0 && ptable) {
                for (int i = 0; i < 8; ++i) {
                    int32_t victim = kernel_ptable_darwin_pick_jetsam_victim(ptable, task->process->pid, 0, 28u, now_ns);
                    if (victim <= 0) break;
                    (void)kernel_process_jetsam_kill(task, victim);
                }
            }
#endif
        }
        break;
    }
    case 440: { // memorystatus_control
        uint32_t cmd = (uint32_t)args[0];
        int32_t target = (int32_t)args[1];
        KernelProcessTable *ptable = kernel_cred_table(task->process);
        if (cmd == 2 && target > 0 && ptable && args[3] && args[4] >= sizeof(int32_t)) { // MEMORYSTATUS_CMD_SET_PRIORITY_PROPERTIES
            int32_t prio = 0;
            if (guest_copy_in(memory, args[3], &prio, sizeof(prio))) {
                result.value = -LINUX_EFAULT;
            } else {
                uint64_t now_ns = (uint64_t)kernel_clock_monotonic_ns();
                result.value = kernel_ptable_darwin_set_jetsam_priority(ptable, task->process->pid, target, prio, now_ns);
#ifdef __ANDROID__
                if (result.value == 0) {
                    for (int i = 0; i < 8; ++i) {
                        int32_t victim = kernel_ptable_darwin_pick_jetsam_victim(ptable, task->process->pid, target, 28u, now_ns);
                        if (victim <= 0) break;
                        (void)kernel_process_jetsam_kill(task, victim);
                    }
                }
#endif
            }
        } else if (cmd == 100 && ptable && args[3] && args[4] >= 32u && (args[4] % 32u) == 0u && args[4] <= 4096u) { // MEMORYSTATUS_CMD_GRP_SET_PROPERTIES
            struct {
                int32_t version, pid, priority, use_prob;
                uint64_t user_data;
                int32_t limit_mb;
                uint32_t pad;
            } entries[128];
            size_t nent = (size_t)(args[4] / 32u);
            if (guest_copy_in(memory, args[3], entries, nent * 32u)) {
                result.value = -LINUX_EFAULT;
            } else {
                uint64_t now_ns = (uint64_t)kernel_clock_monotonic_ns();
                for (size_t ei = 0; ei < nent; ++ei) {
                    if (entries[ei].version == 1 && entries[ei].pid > 0)
                        (void)kernel_ptable_darwin_set_jetsam_priority(ptable, task->process->pid, entries[ei].pid,
                                                                       entries[ei].priority, now_ns);
                }
#ifdef __ANDROID__
                for (int i = 0; i < 8; ++i) {
                    int32_t victim = kernel_ptable_darwin_pick_jetsam_victim(ptable, task->process->pid, 0, 28u, now_ns);
                    if (victim <= 0) break;
                    (void)kernel_process_jetsam_kill(task, victim);
                }
#endif
                result.value = 0;
            }
        } else if (cmd == 16 && target > 0 && ptable) { // MEMORYSTATUS_CMD_SET_PROCESS_IS_MANAGED
            int managed = args[2] != 0;
            result.value = kernel_ptable_darwin_memorystatus_managed(ptable, task->process->pid, target, 1, &managed);
        } else if (cmd == 17 && target > 0 && ptable) { // MEMORYSTATUS_CMD_GET_PROCESS_IS_MANAGED
            int managed = 0;
            int err = kernel_ptable_darwin_memorystatus_managed(ptable, task->process->pid, target, 0, &managed);
            result.value = err ? err : managed;
        } else if ((cmd == 8 || cmd == 11 || cmd == 15) && args[3] && args[4] && args[4] <= 256) {
            uint8_t zero[256] = {0};
            result.value = guest_copy_out(memory, args[3], zero, (size_t)args[4]) ? -LINUX_EFAULT : 0;
        } else {
            result.value = 0;
        }
        break;
    }
    case 337: // sendfile(fd, s, offset, len, hdtr, flags)
        result.value = kernel_files_sendfile_bsd(task->process->files, memory, args);
        break;
    case 454: // system_override
        result.value = 0;
        break;
    case 462: { // clonefileat(src_dirfd, src, dst_dirfd, dst, flags)
        if (!args[1] || !args[3]) {
            result.value = -LINUX_EFAULT;
        } else {
            int src_dirfd = (int)args[0] == DARWIN_AT_FDCWD ? KERNEL_AT_FDCWD : (int)args[0];
            int dst_dirfd = (int)args[2] == DARWIN_AT_FDCWD ? KERNEL_AT_FDCWD : (int)args[2];
            result.value = kernel_files_clonefileat(task->process->files, memory, src_dirfd, args[1],
                                                    dst_dirfd, args[3], (uint32_t)args[4]);
        }
        break;
    }
    case 517: { // fclonefileat(src_fd, dst_dirfd, dst, flags)
        if (!args[2]) {
            result.value = -LINUX_EFAULT;
        } else {
            int dst_dirfd = (int)args[1] == DARWIN_AT_FDCWD ? KERNEL_AT_FDCWD : (int)args[1];
            result.value = kernel_files_clonefileat(task->process->files, memory, (int)args[0], 0,
                                                    dst_dirfd, args[2], (uint32_t)args[3]);
        }
        break;
    }
    case 482: { // thread_selfusage -> non-zero monotonic mach timebase ticks (0 causes clock_gettime(CLOCK_THREAD_CPUTIME_ID) to fail)
        uint64_t ticks = darwin && darwin->absolute_ticks
            ? darwin->absolute_ticks()
            : (uint64_t)kernel_clock_monotonic_ns();
        if (ticks == 0) ticks = 1;
        result.value = (int64_t)(ticks & INT64_MAX);
        break;
    }
    case 494: { // persona
        uint32_t op = (uint32_t)args[0];
        if (op == 3 && args[3]) { // PERSONA_OP_GET
            uint32_t id = 0;
            result.value = guest_copy_out(memory, args[3], &id, sizeof(id)) ? -LINUX_EFAULT : 0;
        } else if ((op == 4 || op == 6) && args[2]) { // PERSONA_OP_INFO, PERSONA_OP_PIDINFO
            uint32_t ver = 0;
            if (guest_copy_in(memory, args[2], &ver, sizeof(ver))) result.value = -LINUX_EFAULT;
            else {
                uint8_t info[336] = {0};
                memcpy(info, &ver, sizeof(ver));
                result.value = guest_copy_out(memory, args[2], info, sizeof(info)) ? -LINUX_EFAULT : 0;
            }
        } else {
            result.value = 0;
        }
        break;
    }
    case 520: // terminate_with_payload
        if (linux_trace_mask() & TRACE_CAT_SIG) {
            char reason[256] = {0};
            if (args[5]) (void)guest_copy_string(memory, args[5], reason, sizeof(reason) - 1);
            fprintf(stderr, "[trace:sig %d] terminate_with_payload target=%llu ns=%llu code=%#llx reason=\"%s\" comm=%s\n",
                    task->tid, (unsigned long long)args[0], (unsigned long long)args[1],
                    (unsigned long long)args[2], reason, task->comm);
        }
        call.args[0] = args[0];
        call.args[1] = 9; // SIGKILL
        call.number = 129; // kill
        break;
    case 521: // abort_with_payload
        if (linux_trace_mask() & TRACE_CAT_SIG) {
            char reason[256] = {0};
            if (args[4]) (void)guest_copy_string(memory, args[4], reason, sizeof(reason) - 1);
            fprintf(stderr, "[trace:sig %d] abort_with_payload ns=%llu code=%#llx reason=\"%s\" comm=%s\n",
                    task->tid, (unsigned long long)args[0], (unsigned long long)args[1], reason, task->comm);
        }
        call.args[0] = (uint64_t)kernel_getpid(task);
        call.args[1] = 6; // SIGABRT
        call.number = 129; // kill
        break;
    case 529: // os_fault_with_payload
        result.value = 0;
        break;
    case 483: { // csrctl (CSR_SYSCALL_CHECK=0, CSR_SYSCALL_GET_ACTIVE_CONFIG=1, CSR_SYSCALL_CHECK_ALLOW_DEVICE_CONFIGURATION=2)
        uint32_t op = (uint32_t)args[0];
        if (op == 0 || op == 2) {
            result.value = 0;
        } else if (op == 1) {
            uint32_t cfg = 0x7fu;
            if (args[2] < sizeof(cfg)) result.value = -LINUX_EINVAL;
            else result.value = guest_copy_out(memory, args[1], &cfg, sizeof(cfg)) ? -LINUX_EFAULT : 0;
        } else {
            result.value = -LINUX_EINVAL;
        }
        break;
    }
    case 499: { // work_interval_ctl
        uint32_t op = (uint32_t)args[0];
        uint64_t arg = args[2], len = args[3];
        result.value = 0;
        if (op == 1) { // CREATE
            uint64_t id = ++state->last_activity_id;
            if (len < sizeof(id) || guest_copy_out(memory, arg, &id, sizeof(id))) result.value = -LINUX_EFAULT;
        } else if (op == 4) { // CREATE2
            struct { uint64_t id; uint32_t port, flags; } params = {0};
            if (len < sizeof(params) || guest_copy_in(memory, arg, &params, sizeof(params))) {
                result.value = -LINUX_EFAULT;
            } else {
                params.id = ++state->last_activity_id;
                if (params.flags & 1u) { // WORK_INTERVAL_FLAG_JOINABLE
                    uint32_t name = darwin_receive_port(state, 0, 0, 0);
                    if (name) {
                        DarwinPort *port = darwin_port(state, name);
                        port->send_refs = 1;
                        params.port = name;
                    }
                }
                if (guest_copy_out(memory, arg, &params, sizeof(params))) result.value = -LINUX_EFAULT;
            }
        }
        break;
    }
    case 500: result.value = darwin_entropy(task, darwin, call.args[0], call.args[1]); break; // getentropy
    case 515: case 516: case 544: result.value = darwin_ulock(task, number, args); break;
    case 0x80000000:                           // ARM64 fast traps (x3 = subcode)
        if (args[3] == 2) {                    // thread_set_tsd_base
            *tls = args[0];
            result.value = 0;
        }
        break;
    case 0xfffffffd:                           // mach_absolute_time_kernel (mov w16, #-3)
    case -3:
        result.value = (int64_t)(darwin && darwin->absolute_ticks
            ? darwin->absolute_ticks() : (uint64_t)kernel_clock_monotonic_ns());
        break;
    case 0xfffffffc:                           // mach_continuous_time_kernel (mov w16, #-4)
    case -4:
        result.value = (int64_t)(darwin && darwin->continuous_ticks
            ? darwin->continuous_ticks() : (uint64_t)kernel_clock_monotonic_ns());
        break;
    default: break;
    }
    if (call.number) {
        result = kernel_darwin_linux_syscall(task, &call);
        // XNU credentials (p_ucred) are process-wide; Linux setuid/setgid/setreuid/setregid/setgroups
        // only update the calling task, so propagate them to all sibling threads on Darwin.
        if (result.value == 0 &&
            (number == 23 || number == 80 || number == 126 || number == 127 || number == 181 || number == 243)) {
            KernelCredentials cred = *kernel_task_cred(task);
            for (KernelTask *thread = task->process->tasks; thread; thread = thread->next_task) {
                if (thread != task) kernel_cred_commit(thread, &cred);
                thread->secure_exec = task->secure_exec;
            }
        }
    }
    {
        uint32_t pos = kernel_darwin_thread(task)->trace_ring_pos++;
        int64_t enter_ns = kernel_darwin_thread(task)->trace_enter_ns;
        int64_t now_ns = enter_ns ? kernel_clock_monotonic_ns() : 0;
        kernel_darwin_thread(task)->trace_ring[pos & (DARWIN_TRACE_RING - 1)] = (DarwinTraceEntry){
            .number = number,
            .ret = result.value,
            .enter_ns = enter_ns,
            .dur_ns = enter_ns && now_ns >= enter_ns ? now_ns - enter_ns : 0,
            .arg0 = args[0],
            .arg1 = args[1],
            .pc = kernel_darwin_thread(task)->trace_pc,
        };
    }
    if (psynch_locked) kernel_mutex_unlock(&state->psynch_lock);
    if (locked) {
        kernel_darwin_thread(task)->abi_lock_held = 0;
        darwin_abi_unlock_raw(task->process, state);
    }
    if (stats_began >= 0 && result.value != KERNEL_PARK)
        darwin_syscall_stats_note(task, number, kernel_clock_monotonic_ns() - stats_began);
    return result;
}

int kernel_darwin_signal_frame(const GuestMemory *memory, GuestContext *regs,
                               const KernelSignalDelivery *d) {
    enum { DARWIN_CLD_KILLED = 2, DARWIN_CLD_DUMPED = 3, DARWIN_SIGCHLD_NUM = 20 };
    uint64_t bit = kernel_darwin_signal_mask(UINT64_C(1) << (d->signal - 1), 1);
    if (!bit) return -LINUX_EINVAL;
    int darwin_signo = __builtin_ctzll(bit) + 1;
    int32_t status = d->info.ssi_status;
    if (darwin_signo == DARWIN_SIGCHLD_NUM &&
        (d->info.ssi_code == DARWIN_CLD_KILLED || d->info.ssi_code == DARWIN_CLD_DUMPED))
        status = kernel_darwin_wait_status(status);
    uint32_t saved_mask = (uint32_t)kernel_darwin_signal_mask(d->saved_mask, 1);
    return darwin_arm64_signal_frame_push(memory, regs, d, saved_mask, darwin_signo, status);
}

int kernel_darwin_sigreturn(KernelTask *task, GuestContext *regs, uint64_t ucontext_addr) {
    if (!task || !regs) return -LINUX_EINVAL;
    uint32_t darwin_mask = 0;
    int err = darwin_arm64_signal_frame_pop(task->process->memory, regs, ucontext_addr, &darwin_mask);
    if (err) return err;
    kernel_signal_swap_mask(task, kernel_darwin_signal_mask(darwin_mask, 0));
    return 0;
}

static void darwin_inherit_registered(DarwinAbiState *state, uint32_t handles[3], int allow_owned) {
    if (!state->channels) return;
    for (size_t i = 0; i < 3; ++i) {
        const DarwinPort *port = darwin_port(state, state->registered_ports[i]);
        if (port && (allow_owned || port->channel_owner != state->channels->table->self)) handles[i] = port->channel;
    }
}

static void darwin_restore_registered(DarwinAbiState *state, KernelChannels *channels, const uint32_t handles[3],
                                      DarwinPort *reused_page0) {
    // After a multithreaded host fork, never call free() or calloc() on the parent's copied
    // heap allocations (not async-signal-safe and can abort/deadlock on host malloc locks).
    // When reused_page0 is provided, zero and reuse page 0 so up to 3 inherited ports import
    // without touching host malloc.
    kernel_darwin_surface_forget(state, 0);
    // Zeroed where it lies: an aggregate assignment may put a second one, over a megabyte, on the
    // fork child's stack.
    memset(state, 0, offsetof(DarwinAbiState, process));
    state->channels = channels;
    if (reused_page0) {
        memset(reused_page0, 0, DARWIN_PORT_PAGE * sizeof(*reused_page0));
        state->port_pages[0] = reused_page0;
    }
    for (size_t i = 0; i < 3; ++i)
        if (handles[i]) state->registered_ports[i] = darwin_mach_import(state, handles[i], 0);
}

void kernel_darwin_fork(DarwinAbiState *state) {
    state->pending_vault = (DarwinVaultLabel){0};
    uint32_t handles[3] = {0};
    darwin_inherit_registered(state, handles, 1);
    DarwinBootstrapPort bootstrap = state->bootstrap;
    uint32_t access = state->task_access_channel;
    uint32_t debug = state->debug_control_channel;
    if (debug) kernel_channel_sender_add(state->channels, debug);
    int storage_folders = state->storage_folders;
    enum DarwinPlatformCode platform_code = state->platform_code;
    uint8_t active = state->active;
    uint64_t shared_cache_base = state->shared_cache_base;
    int signer_verified = state->executable_signer_verified;
    uint8_t signer[sizeof(state->executable_signer)];
    memcpy(signer, state->executable_signer, sizeof(signer));
    char home[256];
    memcpy(home, state->home, sizeof(home));
    DarwinPort *reused_page0 = state->port_pages[0];
    // Drop copied heap pointers without calling free() (unsafe after multithreaded host fork).
    state->sandbox_references = NULL;
    state->sandbox_reference_count = 0;
    state->active_channel_ports = NULL;
    state->active_channel_count = state->active_channel_cap = 0;
    state->poll_mach_buf = NULL;
    state->xpc_out_buf = NULL;
    state->scratch_count = 0;
    state->pkt_pool = NULL;
    state->pkt_pool_count = 0;
    if (kernel_current && kernel_darwin_thread(kernel_current)) kernel_darwin_thread(kernel_current)->wait_blocker = NULL;
    state->cfprefsd = NULL;
    state->pasteboard = NULL;
    state->trustd = NULL;
    state->opened_paths = NULL;
    darwin_restore_registered(state, state->channels, handles, reused_page0);
    state->bootstrap = bootstrap;
    state->task_access_channel = access;
    state->debug_control_channel = debug;
    memcpy(state->home, home, sizeof(home));
    state->storage_folders = storage_folders;
    state->platform_code = platform_code;
    state->active = active;
    state->shared_cache_base = shared_cache_base;
    state->executable_signer_verified = signer_verified;
    memcpy(state->executable_signer, signer, sizeof(signer));
    kernel_mutex_init_fair(&state->abi_lock);
    state->abi_lock_ready = 1;
    kernel_mutex_init(&state->gpu_lock);
    state->gpu_lock_ready = 1;
    kernel_mutex_init(&state->psynch_lock);
    state->psynch_lock_ready = 1;
}

void kernel_darwin_thread_forked(KernelTask *task) {
    DarwinAbiThread *thread = kernel_darwin_thread(task);
    task->cred_override = NULL;
    // XNU's fork_create_child: no inherited workqueue or workloop binding, thread port (so that
    // thread_self_trap yields DARWIN_THREAD_SELF), special reply port, voucher or credentials.
    thread->stack_bottom = 0;
    thread->pthread = 0;
    thread->workloop = 0;
    thread->self_port = 0;
    thread->special_reply_port = 0;
    thread->priority = 0;
    thread->voucher = 0;
    thread->restart_pending = 0;
    thread->event_manager = 0;
    thread->mach_send_done = 0;
    thread->abi_lock_held = 0;
    thread->has_thread_ids = 0;
    memset(&thread->thread_cred, 0, sizeof(thread->thread_cred));
    thread->cancel_state = 0;
    thread->suspend_count = 0;
    thread->suspend_blocker = NULL;
    thread->receipt_pos = 0;
    thread->kevent_fault_pos = 0;
}

void kernel_darwin_relay_task(KernelTask *holder, DarwinAbiThread *thread, KernelProcess *process) {
    *thread = (DarwinAbiThread){.abi_lock_held = 1};
    *holder = (KernelTask){.process = process, .personality_thread = thread};
    holder->work = &holder->own_work;
    for (KernelTask *t = process->tasks; t; t = t->next_task) {
        if (!t->has_cred) continue;
        holder->cred = t->cred;
        holder->has_cred = 1;
        holder->secure_exec = t->secure_exec;
        break;
    }
}

void kernel_darwin_set_platform_code(KernelProcess *process, enum DarwinPlatformCode code) {
    enum DarwinPlatformCode old = kernel_darwin_state(process)->platform_code;
    if (old == code) return;
    kernel_darwin_state(process)->platform_code = code;
    if (old == DARWIN_PLATFORM_CODE_VERIFIED || code == DARWIN_PLATFORM_CODE_VERIFIED)
        kernel_ptable_set_darwin_platform(kernel_cred_table(process), process->pid,
                                          code == DARWIN_PLATFORM_CODE_VERIFIED);
}

static void darwin_release_resources(DarwinAbiState *state, const DarwinHost *darwin) {
    state->pending_vault = (DarwinVaultLabel){0};
    darwin_sandbox_references_clear(state);
    if (state->debug_control_channel) {
        kernel_channel_sender_drop(state->channels, state->debug_control_channel);
        state->debug_control_channel = 0;
    }
    for (size_t i = 0; i < state->port_slots; ++i) {
        DarwinPort *port = darwin_port_at(state, i);
        if (port->counted_sender && port->channel && state->channels) {
            kernel_channel_sender_drop(state->channels, port->channel);
            port->counted_sender = 0;
        }
        if (port->kind == DARWIN_PORT_REMOTE && port->send_once_refs) {
            for (uint32_t r = 0; r < port->send_once_refs; ++r)
                darwin_mach_send_once_notify(state, port);
            port->send_once_refs = 0;
        }
        if (port->channel_owner || port->messages || port->receiver || port->receivers || port->members || port->sets)
            darwin_mach_clear(state, darwin, port);
        if (port->kind == DARWIN_PORT_SERVICE && port->endpoint && darwin->service_release)
            darwin->service_release(port->endpoint);
        if (darwin_object_port(port)) darwin_object_port_drop(state, port);
    }
    while (state->pkt_pool) {
        DarwinMachPacket *next = state->pkt_pool->next;
        free(state->pkt_pool);
        state->pkt_pool = next;
    }
    state->pkt_pool_count = 0;
    if (state->gpu_ready) {
        kernel_gpu_context_destroy(&state->gpu);
        state->gpu_ready = 0;
    }
    if (state->channel_notify_armed || state->channel_writable_armed) {
        Instance *inst = state->memory_instance;
        if (!inst && kernel_current && kernel_current->process && kernel_darwin_state(kernel_current->process) == state)
            inst = kernel_current->process->instance;
        if (inst && inst->wake && inst->events) {
            kernel_wake_disarm(inst->wake, &inst->events->channel_notify);
            kernel_wake_disarm(inst->wake, &inst->events->channel_writable);
        }
        state->channel_notify_armed = state->channel_writable_armed = 0;
    }
    kernel_darwin_surface_forget(state, 1);
    kernel_instance_reap_backings(state->memory_instance);
    darwin_cfprefsd_destroy(state->cfprefsd);
    state->cfprefsd = NULL;
    darwin_pasteboard_destroy(state->pasteboard);
    state->pasteboard = NULL;
    darwin_trustd_destroy(state->trustd);
    state->trustd = NULL;
    darwin_windowserver_release(&state->windowserver);
    darwin_opened_paths_destroy(state->opened_paths);
    state->opened_paths = NULL;
}

// A dedicated worker is about to _exit. Finish cross-process notifications and release
// shared resources, but keep the namespace locked until the host reclaims the process.
// A sibling in kevent64 may still be walking port_pages, and Mach waiters can retain
// pointers into those pages across a sleep. Never destroy their mutex or reopen it.
void kernel_darwin_worker_exit(KernelProcess *process, const DarwinHost *darwin) {
    DarwinAbiState *state = kernel_darwin_state(process);
    darwin_abi_lock_ensure(state);
    const DarwinAbiThread *self = darwin_current_thread(process);
    if (!self || !self->abi_lock_held) {
        if (!kernel_mutex_trylock(&state->abi_lock)) {
            // A fatal signal can arrive with SIGNAL held. An ABI owner may need it to finish.
            kernel_block_begin_current();
            kernel_mutex_lock(&state->abi_lock);
            kernel_block_end_current();
        }
    }
    darwin_release_resources(state, darwin);
}

void kernel_darwin_reset(DarwinAbiState *state, const DarwinHost *darwin, int preserve_registered) {
    uint32_t handles[3] = {0};
    DarwinBootstrapPort bootstrap = preserve_registered ? state->bootstrap : (DarwinBootstrapPort){0};
    uint32_t access = preserve_registered ? state->task_access_channel : 0;
    uint32_t debug = preserve_registered ? state->debug_control_channel : 0;
    char home[256];
    memcpy(home, state->home, sizeof(home));
    if (debug) state->debug_control_channel = 0; // transfer the reference across exec
    if (preserve_registered) darwin_inherit_registered(state, handles, 0);
    darwin_release_resources(state, darwin);
    free(state->active_channel_ports);
    state->active_channel_ports = NULL;
    state->active_channel_count = state->active_channel_cap = 0;
    free(state->poll_mach_buf);
    state->poll_mach_buf = NULL;
    free(state->xpc_out_buf);
    state->xpc_out_buf = NULL;
    state->scratch_count = 0;
    for (size_t p = 0; p < DARWIN_PORT_PAGES; ++p) {
        if (state->port_pages[p]) {
            for (size_t i = 0; i < DARWIN_PORT_PAGE; ++i) {
                if (state->port_pages[p][i].semaphore_view) {
                    host_memory_unmap(state->port_pages[p][i].semaphore_view,
                                      state->port_pages[p][i].semaphore_size);
                }
            }
        }
        free(state->port_pages[p]);
        state->port_pages[p] = NULL;
    }
    if (state->abi_lock_ready) {
        kernel_mutex_destroy(&state->abi_lock);
        state->abi_lock_ready = 0;
    }
    if (state->gpu_lock_ready) {
        kernel_mutex_destroy(&state->gpu_lock);
        state->gpu_lock_ready = 0;
    }
    if (state->psynch_lock_ready) {
        kernel_mutex_destroy(&state->psynch_lock);
        state->psynch_lock_ready = 0;
    }
    darwin_restore_registered(state, state->channels, handles, NULL);
    state->bootstrap = bootstrap;
    state->task_access_channel = access;
    state->debug_control_channel = debug;
    memcpy(state->home, home, sizeof(home));
    kernel_mutex_init_fair(&state->abi_lock);
    state->abi_lock_ready = 1;
    kernel_mutex_init(&state->gpu_lock);
    state->gpu_lock_ready = 1;
    kernel_mutex_init(&state->psynch_lock);
    state->psynch_lock_ready = 1;
}

