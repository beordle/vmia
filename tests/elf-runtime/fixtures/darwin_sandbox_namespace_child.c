#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <time.h>
#include <unistd.h>
#include <sys/xattr.h>

enum {
    INBOUND_LISTENER = 20, INBOUND_UNCONNECTED, INBOUND_CONNECTED, INBOUND_LOCAL_PAIR,
};

static int verify_sysv_denied(void) {
    return msgget(IPC_PRIVATE, 0600) != -1 || errno != EPERM ||
           semget(IPC_PRIVATE, 1, 0600) != -1 || errno != EPERM ||
           shmget(IPC_PRIVATE, 4096, 0600) != -1 || errno != EPERM;
}

#if defined(__APPLE__)

#include <dlfcn.h>
#include <IOKit/IOKitLib.h>
#include <libproc.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>

extern int sandbox_check(pid_t pid, const char *operation, int filter, ...);
extern int sandbox_check_by_audit_token(audit_token_t audit, const char *operation, int filter, ...);

static int create_file(int directory, const char *name) {
    int file = openat(directory, name, O_CREAT | O_EXCL | O_WRONLY, 0600);
    return file < 0 || close(file);
}

static int create_script(const char *path, const char *source) {
    int file = open(path, O_CREAT | O_EXCL | O_WRONLY, 0700);
    if (file < 0) return 1;
    size_t size = strlen(source);
    ssize_t written = write(file, source, size);
    return close(file) || written != (ssize_t)size;
}

static int apply_policy(const char *source) {
    struct SandboxProfile;
    void *library = dlopen("/usr/lib/libsandbox.1.dylib", RTLD_LAZY);
    if (!library) return 1;
    struct SandboxProfile *(*compile)(const char *, void *, char **) = dlsym(library, "sandbox_compile_string");
    int (*apply)(struct SandboxProfile *) = dlsym(library, "sandbox_apply");
    void (*release)(struct SandboxProfile *) = dlsym(library, "sandbox_free_profile");
    if (!compile || !apply || !release) return 1;
    char *error = NULL;
    struct SandboxProfile *profile = compile(source, NULL, &error);
    if (!profile) return 1;
    int result = apply(profile);
    release(profile);
    return result;
}

static int install_policy(const char *directory) {
    char source[4096];
    int length = snprintf(source, sizeof(source),
        "(version 1) (allow default) (allow file-write-setugid) "
        "(deny ipc-sysv* file-search system-kas-info appleevent-send authorization-right-obtain job-creation pseudo-tty) "
        "(deny lsopen opendirectory-user-modify device-camera device-microphone "
        "darwin-notification-post distributed-notification-post) "
        "(allow darwin-notification-post (notification-name \"com.vmia.notify\")) "
        "(deny system-info (info-type \"net.link.addr\")) "
        "(deny user-preference*) "
        "(allow user-preference-read (preference-domain \"com.vmia.read\")) "
        "(deny managed-preference-read) "
        "(allow managed-preference-read (preference-domain \"com.vmia.managed\")) "
        "(allow user-preference-write (preference-domain \"com.vmia.write\")) "
        "(deny file-write-finderinfo (literal \"/vmia-xattr-restricted\")) "
        "(deny file-write-acl (literal \"/vmia-xattr-open\")) "
        "(deny ipc-posix-sem*) "
        "(deny network-outbound) "
        "(allow network-outbound (literal \"%s/policy-listen\") (control-name \"com.apple.flow-divert\")) "
        "(deny network-bind (literal \"%s/policy-bind-denied\")) "
        "(deny file-write-unlink (subpath \"%s/blocked\")) "
        "(deny file-write-create (subpath \"%s/create-blocked\")) "
        "(deny file-write-create (require-all (subpath \"%s/typed\") (vnode-type REGULAR-FILE))) "
        "(deny file-write-data file-map-executable (subpath \"%s/write-blocked\")) "
        "(deny file-write-data (literal \"/dev/pts/ptmx\")) "
        "(deny file-write-mode file-write-owner file-write-times file-ioctl (subpath \"%s/metadata-blocked\")) "
        "(deny system-fsctl (fsctl-command (_IO \"J\" 106))) "
        "(deny file-write-mode (literal \"%s/meta-mode-only\")) "
        "(deny file-write-owner (literal \"%s/meta-owner-only\")) "
        "(deny process-exec (literal \"/usr/bin/true\") (literal \"/parent\") "
        "(literal \"%s/metadata-blocked/script\")) "
        "(allow process-exec (with no-sandbox) (literal \"/namespace-child\") "
        "(literal \"%s/exec-keep-script\" \"%s/exec-invalid\")) "
        "(allow process-exec-interpreter (with no-sandbox) (literal \"/namespace-exec-interpreter\")) "
        "(allow process-exec-interpreter (literal \"/usr/bin/true\" \"/namespace-child\")) "
        "(deny process-exec-interpreter (literal \"/usr/bin/false\")) "
        "(deny file-read* (literal \"/vmia-xattr-restricted\") (regex #\"/vmia-xattr-pattern$\")) "
        "(allow file-read-data file-read-metadata) "
        "(deny file-read-data (regex #\"^/vmia-read-policy/[a-zA-Z0-9-]+/blocked$\")) "
        "(deny file-read-xattr file-write-xattr (xattr \"com.example.vmia.named\")) "
        "(deny file-write-xattr (literal \"/vmia-xattr-restricted\") (regex #\"/vmia-xattr-pattern$\")) "
        "(deny file-mknod (subpath \"%s/typed\")) "
        "(deny file-mount (literal \"%s/mount-blocked\")) "
        "(deny file-unmount (literal \"%s/unmount-blocked\")) "
        "(deny signal) (allow signal (target children)) "
        "(deny process-info-listpids process-info-pidinfo process-info-setcontrol process-info-pidfdinfo process-info-rusage) "
        "(allow process-info-pidinfo (target self)) "
        "(deny iokit-open-user-client (iokit-connection \"IOSurfaceRoot\" \"IOMobileFramebufferUserClient\"))",
        directory, directory, directory, directory, directory, directory, directory, directory, directory, directory,
        directory, directory, directory, directory, directory);
    if (length < 0 || (size_t)length >= sizeof(source)) return 1;
    return apply_policy(source);
}

enum { EXEC_DENIED = 43, SANDBOX_FILTER_PATH = 1 };

static int verify_file_data_policy(int opened) {
    const char *path = "/vmia-read-policy/AB-19/blocked";
    char saved;
    if (open(path, O_RDONLY) != -1 || errno != EPERM ||
        access(path, R_OK) != -1 || errno != EPERM ||
        open("/vmia-read-policy/alias", O_RDONLY) != -1 || errno != EPERM ||
        pread(opened, &saved, 1, 0) != 1 || saved != 'r' || fsync(opened) || close(opened))
        return 1;
    int other = open("/vmia-read-policy/AB-19/blocked-extra", O_RDONLY);
    return other < 0 || close(other);
}

static int verify_process_list(void) {
    pid_t ids[64], self = getpid();
    if (proc_listpids(PROC_ALL_PIDS, 0, NULL, 0) < 21 * (int)sizeof(ids[0]) ||
        proc_listpids(0, 0, NULL, 0) < 21 * (int)sizeof(ids[0]) ||
        proc_listpids(0, 0, ids, sizeof(ids)) ||
        proc_listpids(PROC_ALL_PIDS, 0, ids, 1) || errno != ENOMEM) return 1;
    int bytes = proc_listpids(PROC_PPID_ONLY, getppid(), ids, sizeof(ids));
    for (int i = 0; i < bytes / (int)sizeof(ids[0]); ++i)
        if (ids[i] == self) return 0;
    return 1;
}

static int verify_process_info_policy(void) {
    struct proc_bsdshortinfo info;
    pid_t ids[4], self = getpid();
    return proc_pidinfo(self, PROC_PIDT_SHORTBSDINFO, 0, &info, sizeof(info)) != sizeof(info) ||
           info.pbsi_pid != (uint32_t)self ||
           proc_pidinfo(getppid(), PROC_PIDT_SHORTBSDINFO, 0, &info, sizeof(info)) || errno != EPERM ||
           proc_listpids(PROC_ALL_PIDS, 0, NULL, 0) || errno != EPERM ||
           proc_listpids(PROC_ALL_PIDS, 0, ids, sizeof(ids)) || errno != EPERM ||
           pthread_setname_np("vmia-sandbox") != -1 || errno != EPERM;
}

static int verify_service_policy(void) {
    enum { FILTER_NONE = 0, FILTER_APPLEEVENT_DESTINATION = 4, FILTER_RIGHT_NAME = 5, FILTER_PREFERENCE_DOMAIN = 6,
           FILTER_INFO_TYPE = 8, FILTER_NOTIFICATION = 9 };
    audit_token_t token;
    mach_msg_type_number_t words = TASK_AUDIT_TOKEN_COUNT;
    if (task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&token, &words) != KERN_SUCCESS ||
        words != TASK_AUDIT_TOKEN_COUNT) return 1;
    if (sandbox_check_by_audit_token(token, "job-creation", FILTER_NONE) != 1 ||
        sandbox_check_by_audit_token(token, "appleevent-send", FILTER_APPLEEVENT_DESTINATION, "com.apple.finder") != 1 ||
        sandbox_check_by_audit_token(token, "authorization-right-obtain", FILTER_RIGHT_NAME, "system.preferences") != 1 ||
        sandbox_check(getppid(), "job-creation", FILTER_NONE) != 0) return 1;
    if (sandbox_check_by_audit_token(token, "darwin-notification-post", FILTER_NOTIFICATION, "com.vmia.notify") ||
        sandbox_check_by_audit_token(token, "darwin-notification-post", FILTER_NOTIFICATION, "com.VMIA.notify") != 1 ||
        sandbox_check_by_audit_token(token, "darwin-notification-post", FILTER_NONE) != 1 ||
        sandbox_check_by_audit_token(token, "system-info", FILTER_INFO_TYPE, "net.link.addr") != 1 ||
        sandbox_check_by_audit_token(token, "system-info", FILTER_INFO_TYPE, "hw.uuid") ||
        sandbox_check_by_audit_token(token, "lsopen", FILTER_NONE) != 1 ||
        sandbox_check_by_audit_token(token, "opendirectory-user-modify", FILTER_NONE) != 1) return 1;
    if (sandbox_check_by_audit_token(token, "distributed-notification-post", FILTER_NONE) != 1) return 1;
    int64_t (*retain)(const audit_token_t *) = dlsym(RTLD_DEFAULT, "sandbox_reference_retain_by_audit_token");
    int (*check)(int64_t, const char *, int, ...) = dlsym(RTLD_DEFAULT, "sandbox_check_by_reference");
    int (*release)(int64_t) = dlsym(RTLD_DEFAULT, "sandbox_reference_release");
    if (!retain || !check || !release || retain(&token) != -1 || errno != EPERM ||
        check(1, "distributed-notification-post", FILTER_NONE) != -1 || errno != EPERM ||
        release(1) != -1 || errno != EPERM) return 1;
    if (sandbox_check_by_audit_token(token, "user-preference-read", FILTER_PREFERENCE_DOMAIN, "com.vmia.read") ||
        sandbox_check_by_audit_token(token, "user-preference-read", FILTER_PREFERENCE_DOMAIN, "com.vmia.managed") != 1 ||
        sandbox_check_by_audit_token(token, "managed-preference-read", FILTER_PREFERENCE_DOMAIN, "com.vmia.managed") ||
        sandbox_check_by_audit_token(token, "managed-preference-read", FILTER_PREFERENCE_DOMAIN, "com.vmia.read") != 1 ||
        sandbox_check_by_audit_token(token, "user-preference-write", FILTER_PREFERENCE_DOMAIN, "com.VMIA.WRITE") ||
        sandbox_check_by_audit_token(token, "user-preference-write", FILTER_PREFERENCE_DOMAIN, "com.vmia.write.extra") != 1 ||
        sandbox_check_by_audit_token(token, "user-preference-write", FILTER_NONE) != 1 ||
        sandbox_check(getppid(), "user-preference-write", FILTER_PREFERENCE_DOMAIN, "com.vmia.write")) return 1;
    token.val[7] ^= 1;
    return sandbox_check_by_audit_token(token, "job-creation", FILTER_NONE) != -1 || errno != ESRCH ||
           sandbox_check_by_audit_token(token, "user-preference-write", FILTER_PREFERENCE_DOMAIN, "com.vmia.write") != -1 ||
           errno != ESRCH;
}

static int check_exec_argument(const char *path, const char *argument, int expected_exit) {
    pid_t child = fork();
    if (!child) {
        execl(path, path, argument, (char *)NULL);
        _exit(errno == EPERM ? EXEC_DENIED : 127);
    }
    int status;
    return child < 0 || waitpid(child, &status, 0) != child ||
           !WIFEXITED(status) || WEXITSTATUS(status) != expected_exit;
}

static int check_exec(const char *path, int expected_exit) {
    return check_exec_argument(path, NULL, expected_exit);
}

static int verify_exec_transitions(void) {
    if (execl("./exec-invalid", "./exec-invalid", (char *)NULL) != -1 || errno != ENOEXEC ||
        sandbox_check(getpid(), NULL, 0) != 1) return 1;
    if (sandbox_check(getpid(), "process-exec", SANDBOX_FILTER_PATH, "/namespace-child") ||
        check_exec_argument("/namespace-child", "sandbox-expect-drop", 0) ||
        check_exec("./exec-keep-script", 0) || check_exec("./exec-release-script", 0)) return 1;
    return sandbox_check(getpid(), NULL, 0) != 1;
}

enum { ROOT_DEVICE_STATUS = 0x40084a6a };

static int verify_controls(int fd, int root) {
    struct winsize size = {0};
    int available = -1;
    char path[1024];
    if (fcntl(fd, F_GETPATH, path) || sandbox_check(getpid(), "file-ioctl", SANDBOX_FILTER_PATH, path) != 1) return 1;
    if (write(fd, "abcd", 4) != 4 || lseek(fd, 1, SEEK_SET) != 1 ||
        ioctl(fd, FIONREAD, &available) || available != 3 ||
        ioctl(fd, FIONCLEX) || (fcntl(fd, F_GETFD) & FD_CLOEXEC) ||
        ioctl(fd, FIOCLEX) || fcntl(fd, F_GETFD) != FD_CLOEXEC ||
        ioctl(fd, TIOCSWINSZ, &size) != -1 || errno != EPERM) return 1;
    if (ioctl(9, FIONREAD, &available) || available) return 1;
    uint64_t status;
    return fsctl("/", ROOT_DEVICE_STATUS, &status, 0) != -1 || errno != EPERM ||
           ffsctl(root, ROOT_DEVICE_STATUS, &status, 0) != -1 || errno != EPERM || close(root);
}

static int verify_xattrs(int restricted) {
    const char *attribute = "com.example.vmia.attribute";
    char value[12];
    return getxattr("/vmia-xattr-open", "com.example.vmia.named", NULL, 0, 0, 0) != -1 || errno != EPERM ||
           setxattr("/vmia-xattr-open", "com.example.vmia.named", "x", 1, 0, XATTR_REPLACE) != -1 || errno != EPERM ||
           removexattr("/vmia-xattr-open", "com.example.vmia.named", 0) != -1 || errno != EPERM ||
           getxattr("/vmia-xattr-open", attribute, NULL, 0, 0, 0) != 6 ||
           getxattr("/vmia-xattr-open", attribute, value, sizeof(value), 0, 0) != 6 ||
           memcmp(value, "sample", 6) ||
           getxattr("/vmia-xattr-open", attribute, value, 1, 0, 0) != -1 || errno != ERANGE ||
           getxattr("/vmia-xattr-open", "user.vmia.vfs-fixture", NULL, 0, 0, 0) != -1 || errno != ENOATTR ||
           sandbox_check(getpid(), "file-read-xattr", SANDBOX_FILTER_PATH, "/vmia-xattr-restricted") != 1 ||
           fgetxattr(restricted, attribute, NULL, 0, 0, 0) != -1 || errno != EPERM ||
           getxattr("/vmia-xattr-restricted", attribute, NULL, 0, 0, 0) != -1 || errno != EPERM ||
           getxattr("/vmia-xattr-pattern", attribute, NULL, 0, 0, 0) != -1 || errno != EPERM ||
           getxattr("/vmia-xattr-alias", attribute, NULL, 0, 0, 0) != -1 || errno != EPERM ||
           getxattr("/vmia-xattr-alias", attribute, NULL, 0, 0, XATTR_NOFOLLOW) != -1 || errno != ENOATTR ||
           sandbox_check(getpid(), "file-write-xattr", SANDBOX_FILTER_PATH, "/vmia-xattr-open") ||
           sandbox_check(getpid(), "file-write-acl", SANDBOX_FILTER_PATH, "/vmia-xattr-open") != 1 ||
           sandbox_check(getpid(), "file-write-acl", SANDBOX_FILTER_PATH, "/vmia-xattr-restricted") ||
           setxattr("/vmia-xattr-open", "com.apple.system.Security", "x", 1, 0, XATTR_CREATE) != -1 ||
           errno != EPERM ||
           removexattr("/vmia-xattr-open", "com.apple.system.Security", 0) != -1 || errno != EPERM ||
           sandbox_check(getpid(), "file-write-xattr", SANDBOX_FILTER_PATH, "/vmia-xattr-restricted") != 1 ||
           setxattr("/vmia-xattr-alias", attribute, "x", 1, 0, XATTR_REPLACE) != -1 || errno != EPERM ||
           removexattr("/vmia-xattr-pattern", attribute, 0) != -1 || errno != EPERM ||
           fsetxattr(restricted, attribute, "x", 1, 0, XATTR_CREATE) != -1 || errno != EPERM ||
           fremovexattr(restricted, attribute, 0) != -1 || errno != EPERM ||
           close(restricted);
}

static int verify_iokit(void) {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("IOSurfaceRoot"));
    if (!service) return 1;
    io_connect_t connection = IO_OBJECT_NULL;
    if (IOServiceOpen(service, mach_task_self(), 0, &connection) != kIOReturnNotPermitted ||
        connection || IOObjectRelease(service)) return 1;
    service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOMobileFramebuffer"));
    return !service || IOServiceOpen(service, mach_task_self(), 0, &connection) != kIOReturnNotPermitted ||
           connection || IOObjectRelease(service);
}

static int verify_creation(int parent, int restricted) {
    int existing = openat(restricted, "keep", O_CREAT | O_WRONLY, 0600);
    if (existing < 0 || close(existing)) return 1;
    if (openat(restricted, "keep", O_CREAT | O_EXCL | O_WRONLY, 0600) != -1 || errno != EEXIST ||
        openat(restricted, "missing", O_CREAT | O_WRONLY, 0600) != -1 || errno != EPERM ||
        open("create-alias/missing", O_CREAT | O_WRONLY, 0600) != -1 || errno != EPERM ||
        mkdirat(restricted, "newdir", 0700) != -1 || errno != EPERM ||
        mkfifo("create-blocked/fifo", 0600) != -1 || errno != EPERM ||
        symlinkat("../source", restricted, "symlink") != -1 || errno != EPERM ||
        linkat(parent, "rename-source", restricted, "hardlink", 0) != -1 || errno != EPERM) return 1;
    struct stat original, unchanged;
    if (fstatat(restricted, "keep", &original, 0) ||
        renameat(parent, "rename-source", restricted, "missing") != -1 || errno != EPERM ||
        renameat(parent, "rename-source", restricted, "keep") != -1 || errno != EPERM ||
        renameatx_np(restricted, "keep", parent, "rename-source", RENAME_SWAP) != -1 || errno != EPERM ||
        fstatat(restricted, "keep", &unchanged, 0) || unchanged.st_ino != original.st_ino) return 1;

    // A real vnode-type rule denies regular files and permits direct creation of other types.
    if (open("typed/regular", O_CREAT | O_WRONLY, 0600) != -1 || errno != EPERM ||
        mkdir("typed/directory", 0700) || symlink("directory", "typed/symlink") ||
        mkfifo("typed/fifo", 0600) || link("rename-source", "hardlink")) return 1;
    return access("create-blocked/missing", F_OK) != -1 || errno != ENOENT;
}

static int verify_writes(int retained, int length) {
    const char *name = "write-blocked/keep";
    int reader = open(name, O_RDONLY);
    if (reader < 0 || close(reader) || access(name, R_OK) ||
        access(name, W_OK) != -1 || errno != EPERM ||
        open(name, O_RDWR) != -1 || errno != EPERM ||
        open(name, O_CREAT | O_WRONLY, 0600) != -1 || errno != EPERM ||
        open(name, O_CREAT | O_EXCL | O_WRONLY, 0600) != -1 || errno != EEXIST ||
        open("write-alias", O_WRONLY) != -1 || errno != EPERM ||
        open("write-blocked/missing", O_RDWR) != -1 || errno != ENOENT ||
        open("write-blocked", O_RDWR) != -1 || errno != EISDIR ||
        open(name, O_RDONLY | O_TRUNC) != -1 || errno != EPERM ||
        truncate(name, 0) != -1 || errno != EPERM) return 1;
    struct stat status;
    if (fstat(retained, &status) || status.st_size != length) return 2;
    int fresh = open("write-blocked/new", O_CREAT | O_WRONLY | O_TRUNC, 0600);
    if (fresh < 0 || write(fresh, "n", 1) != 1 || close(fresh) ||
        pwrite(retained, "r", 1, 0) != 1 || ftruncate(retained, 2 * length)) return 3;
    char *mapping = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, retained, 0);
    if (mapping == MAP_FAILED || mapping[0] != 'r') return 4;
    mapping[0] = 'm';
    char byte = 0;
    if (munmap(mapping, length) || pread(retained, &byte, 1, 0) != 1 || byte != 'm') return 4;
    return 0;
}

static int verify_metadata(int file, int directory) {
    const char *name = "metadata-blocked/keep";
    if (chmod(name, 0644) != -1 || errno != EPERM ||
        chmod("metadata-alias", 0644) != -1 || errno != EPERM ||
        fchmodat(directory, "keep", 0644, 0) != -1 || errno != EPERM ||
        fchmod(file, 0644) != -1 || errno != EPERM ||
        chown(name, getuid(), getgid()) != -1 || errno != EPERM ||
        fchownat(directory, "keep", getuid(), getgid(), 0) != -1 || errno != EPERM ||
        fchown(file, -1, -1) != -1 || errno != EPERM ||
        chmod("metadata-blocked/absent", 0644) != -1 || errno != ENOENT ||
        chown("metadata-blocked/absent", -1, -1) != -1 || errno != ENOENT) return 1;
    struct stat status;
    if (fstat(file, &status) || (status.st_mode & 0777) != 0600) return 2;

    // The operation sees the file's name at mutation time, even on a previously opened FD.
    if (rename(name, "meta-allowed") || chmod("meta-allowed", 0640) ||
        chown("meta-allowed", getuid(), getgid()) ||
        fchmod(file, 0644) || fchown(file, getuid(), getgid()) ||
        fstat(file, &status) || (status.st_mode & 0777) != 0644 ||
        rename("meta-allowed", name)) return 3;
    if (fchmod(file, 0600) != -1 || errno != EPERM || fchown(file, -1, -1) != -1 || errno != EPERM ||
        unlink(name) ||
        fchmod(file, 0600) != -1 || errno != EPERM || fchown(file, -1, -1) != -1 || errno != EPERM) return 4;
    if (chmod("meta-mode-only", 0644) != -1 || errno != EPERM ||
        chown("meta-mode-only", getuid(), getgid()) ||
        chmod("meta-owner-only", 0644) ||
        chown("meta-owner-only", getuid(), getgid()) != -1 || errno != EPERM) return 5;
    return 0;
}

static int verify_times(int file, int directory) {
    const char *name = "metadata-blocked/timestamps";
    struct timeval legacy[2] = {{100000, 120}, {200000, 450}};
    struct timespec precise[2] = {{300000, 321}, {400000, 654}};
    struct stat before, after;
    if (fstat(file, &before) ||
        utimes(name, legacy) != -1 || errno != EPERM ||
        utimes("time-alias", legacy) != -1 || errno != EPERM ||
        futimes(file, legacy) != -1 || errno != EPERM ||
        utimensat(directory, "timestamps", precise, 0) != -1 || errno != EPERM ||
        futimens(file, precise) != -1 || errno != EPERM ||
        fstat(file, &after) || before.st_mtimespec.tv_sec != after.st_mtimespec.tv_sec ||
        before.st_mtimespec.tv_nsec != after.st_mtimespec.tv_nsec ||
        before.st_atimespec.tv_sec != after.st_atimespec.tv_sec ||
        before.st_atimespec.tv_nsec != after.st_atimespec.tv_nsec) return 1;

    if (utimensat(AT_FDCWD, "time-alias", precise, AT_SYMLINK_NOFOLLOW) ||
        lstat("time-alias", &after) || after.st_mtimespec.tv_sec != 400000 ||
        fstat(file, &after) || before.st_mtimespec.tv_sec != after.st_mtimespec.tv_sec ||
        before.st_mtimespec.tv_nsec != after.st_mtimespec.tv_nsec) return 1;

    if (rename(name, "times-allowed") || utimes("times-allowed", legacy) ||
        stat("times-allowed", &after) || after.st_mtimespec.tv_sec != 200000 ||
        after.st_mtimespec.tv_nsec != 450000 ||
        futimes(file, legacy) || fstat(file, &after) || after.st_atimespec.tv_sec != 100000 ||
        after.st_atimespec.tv_nsec != 120000) return 2;
    if (utimensat(AT_FDCWD, "times-allowed", precise, 0) || stat("times-allowed", &after) ||
        after.st_mtimespec.tv_sec != 400000 || after.st_mtimespec.tv_nsec != 654) return 3;
    precise[0].tv_nsec = UTIME_OMIT;
    precise[1] = (struct timespec){500000, 987};
    if (futimens(file, precise) || fstat(file, &after) ||
        after.st_atimespec.tv_sec != 300000 || after.st_atimespec.tv_nsec != 321 ||
        after.st_mtimespec.tv_sec != 500000 || after.st_mtimespec.tv_nsec != 987 ||
        rename("times-allowed", name) || futimens(file, precise) != -1 || errno != EPERM) return 4;
    return 0;
}

static int verify_process_signals(void) {
    if (kill(getpid(), 0) || kill(getppid(), 0) != -1 || errno != EPERM) return 1;
    int gate[2], identities[2];
    if (pipe(gate) || pipe(identities)) return 1;
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
        close(gate[1]);
        close(identities[0]);
        pid_t grandchild = fork();
        if (grandchild < 0) _exit(1);
        if (!grandchild) {
            close(identities[1]);
            char stop;
            _exit(read(gate[0], &stop, 1) != 0);
        }
        int sent = write(identities[1], &grandchild, sizeof(grandchild)) == sizeof(grandchild);
        close(identities[1]);
        int status;
        _exit(waitpid(grandchild, &status, 0) != grandchild || status || !sent);
    }

    close(gate[0]);
    close(identities[1]);
    pid_t grandchild;
    int failed = read(identities[0], &grandchild, sizeof(grandchild)) != sizeof(grandchild) ||
                 kill(child, 0) || kill(child, SIGCONT) || kill(grandchild, 0) != -1 || errno != EPERM;
    close(identities[0]);
    close(gate[1]);
    int status;
    return waitpid(child, &status, 0) != child || status || failed;
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "inbound-policy")) {
        if (apply_policy("(version 1) (allow default) "
                         "(deny network-inbound socket-option* socket-option-get socket-option-set syscall* system-socket)"))
            return 1;
        execl("/namespace-linux", "namespace-linux", "inbound-check", (char *)NULL);
        return 2;
    }
    if (argc >= 2 && !strcmp(argv[1], "sandbox-expect-drop")) return sandbox_check(getpid(), NULL, 0) != 0;
    if (argc >= 2 && !strcmp(argv[1], "sandbox-expect-keep")) return sandbox_check(getpid(), NULL, 0) != 1;
    char scratch[] = "/tmp/vmia-namespace.XXXXXX";
    if (!mkdtemp(scratch) || chdir(scratch)) return 1;
    int root = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    uint64_t root_status, from_fd;
    if (root < 0 || fsctl("/", ROOT_DEVICE_STATUS, &root_status, 0) ||
        ffsctl(root, ROOT_DEVICE_STATUS, &from_fd, 0) || root_status != from_fd) return 1;
    int parent = open(".", O_DIRECTORY | O_CLOEXEC);
    char directory[1024];
    if (parent < 0 || fcntl(parent, F_GETPATH, directory) || mkdir("blocked", 0700) ||
        mkdir("create-blocked", 0700) || mkdir("typed", 0700) || mkdir("write-blocked", 0700) ||
        mkdir("metadata-blocked", 0700)) return 2;
    if (mkdir("mount-blocked", 0700) || mkdir("unmount-blocked", 0700) ||
        mkdir("mount-allowed", 0700) || symlink("mount-blocked", "mount-alias")) return 2;
    int blocked = openat(parent, "blocked", O_DIRECTORY | O_CLOEXEC);
    int restricted = openat(parent, "create-blocked", O_DIRECTORY | O_CLOEXEC);
    if (blocked < 0 || restricted < 0 || mkdirat(blocked, "empty-dir", 0700) || create_file(blocked, "keep") ||
        create_file(parent, "source") || create_file(parent, "delete") || symlink("blocked/keep", "alias") ||
        symlink("blocked", "alias-dir") || create_file(restricted, "keep") || create_file(parent, "rename-source") ||
        symlink("create-blocked", "create-alias")) return 3;
    int retained = open("write-blocked/keep", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    int page = getpagesize();
    if (retained < 0 || ftruncate(retained, page) || symlink("write-blocked/keep", "write-alias")) return 3;
    int metadata_dir = open("metadata-blocked", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    int metadata = open("metadata-blocked/keep", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    int timestamps = open("metadata-blocked/timestamps", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (metadata_dir < 0 || metadata < 0 || timestamps < 0 || create_file(metadata_dir, "linux-keep") ||
        create_file(parent, "meta-mode-only") || create_file(parent, "meta-owner-only") ||
        symlink("metadata-blocked/keep", "metadata-alias") ||
        symlink("metadata-blocked/timestamps", "time-alias") || symlink("/usr/bin/true", "exec-alias") ||
        create_script("allowed-script", "#!/usr/bin/true\n") ||
        create_script("restricted-interpreter", "#!/usr/bin/false\n") ||
        create_script("exec-invalid", "invalid executable\n") ||
        create_script("exec-keep-script", "#!/namespace-child sandbox-expect-keep\n") ||
        create_script("exec-release-script", "#!/namespace-exec-interpreter sandbox-expect-drop\n") ||
        create_script("metadata-blocked/script", "#!/usr/bin/true\n")) return 3;

    int with_xattr = open("/vmia-xattr-restricted", O_RDONLY | O_CLOEXEC);
    int with_read_data = open("/vmia-read-policy/AB-19/blocked", O_RDWR | O_CLOEXEC);
    int camera = open("/dev/video0", O_RDONLY | O_CLOEXEC);
    char pixel;
    if (camera < 0 || read(camera, &pixel, sizeof(pixel)) != sizeof(pixel)) return 39;
    if (verify_process_list()) return 37;
    if (with_read_data < 0 || with_xattr < 0 ||
        fgetxattr(with_xattr, "com.example.vmia.attribute", NULL, 0, 0, 0) != 10 ||
        install_policy(directory)) return 4;
    if (verify_file_data_policy(with_read_data)) return 41;
    if (verify_process_info_policy()) return 38;
    if (open("/dev/video0", O_RDONLY) != -1 || errno != EPERM ||
        read(camera, &pixel, sizeof(pixel)) != -1 || errno != EPERM || close(camera)) return 40;
    if (verify_xattrs(with_xattr)) return 29;
    if (verify_iokit()) return 30;
    if (verify_process_signals()) return 31;
    if (verify_exec_transitions()) return 32;
    if (verify_sysv_denied()) return 34;
    if (verify_service_policy()) return 35;
    if (sandbox_check(getpid(), "file-write-finderinfo", SANDBOX_FILTER_PATH, "/vmia-xattr-restricted") != 1 ||
        sandbox_check(getpid(), "file-write-finderinfo", SANDBOX_FILTER_PATH, "/vmia-xattr-open")) return 36;
    if (sandbox_check(getpid(), "file-mknod", SANDBOX_FILTER_PATH, "typed") != 1 ||
        sandbox_check(getpid(), "file-mount", SANDBOX_FILTER_PATH, "mount-alias") != 1 ||
        sandbox_check(getpid(), "file-mount-update", SANDBOX_FILTER_PATH, "mount-blocked") != 1 ||
        sandbox_check(getpid(), "file-unmount", SANDBOX_FILTER_PATH, "unmount-blocked") != 1 ||
        sandbox_check(getpid(), "file-unmount", SANDBOX_FILTER_PATH, "mount-allowed")) return 33;
    if (verify_controls(metadata, root)) return 27;
    if (sandbox_check(getpid(), "process-exec-interpreter", SANDBOX_FILTER_PATH, "/usr/bin/true") ||
        sandbox_check(getpid(), "process-exec-interpreter", SANDBOX_FILTER_PATH, "/usr/bin/false") != 1 ||
        check_exec("/usr/bin/true", EXEC_DENIED) || check_exec("./exec-alias", EXEC_DENIED) ||
        check_exec("./allowed-script", 0) || check_exec("/usr/bin/false", 1) ||
        check_exec("./restricted-interpreter", EXEC_DENIED) ||
        check_exec("./metadata-blocked/script", EXEC_DENIED)) return 28;
    if (unlinkat(blocked, "keep", 0) != -1 || errno != EPERM ||
        unlink("alias-dir/keep") != -1 || errno != EPERM ||
        rmdir("blocked/empty-dir") != -1 || errno != EPERM ||
        unlinkat(blocked, "missing", 0) != -1 || errno != ENOENT ||
        unlink("delete") || unlink("alias") || access("blocked/keep", F_OK)) return 5;

    struct stat original, unchanged;
    if (fstatat(blocked, "keep", &original, 0) ||
        renameat(blocked, "keep", parent, "escape") != -1 || errno != EPERM ||
        rename("blocked/keep", "blocked/keep") != -1 || errno != EPERM ||
        renameat(parent, "source", blocked, "keep") != -1 || errno != EPERM ||
        renameatx_np(parent, "source", blocked, "keep", RENAME_SWAP) != -1 || errno != EPERM ||
        renameatx_np(parent, "source", blocked, "keep", RENAME_EXCL) != -1 || errno != EEXIST ||
        fstatat(blocked, "keep", &unchanged, 0) || unchanged.st_ino != original.st_ino) return 6;
    if (renameatx_np(parent, "source", blocked, "missing", RENAME_EXCL) ||
        create_file(parent, "source") || renameat(parent, "source", blocked, "new") ||
        fstatat(blocked, "new", &unchanged, 0)) return 7;
    if (verify_creation(parent, restricted)) return 8;
    int writes = verify_writes(retained, page);
    if (writes) return 10 + writes;
    if (close(retained)) return 15;
    int changes = verify_metadata(metadata, metadata_dir);
    if (changes) return 15 + changes;
    int times = verify_times(timestamps, metadata_dir);
    if (times) return 21 + times;
    if (close(timestamps) || close(metadata) || close(metadata_dir)) return 26;

#ifdef VMIA_MIXED_EXEC
    // The shared process policy still applies after replacing a Mach-O with a Linux ELF.
    pid_t child = fork();
    if (!child) {
        execl("/namespace-linux", "namespace-linux", (char *)NULL);
        _exit(127);
    }
    int status;
    if (child < 0 || waitpid(child, &status, 0) != child || status || access("blocked/keep", F_OK)) return 9;
#endif

    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) != sizeof(message) - 1;
}

#else

#include <dirent.h>
#include <linux/netlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

static int prepare_inbound_sockets(void) {
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    int client = socket(AF_INET, SOCK_STREAM, 0);
    int unconnected = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    int connected = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    int routing = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    int pair[2];
    if (listener < 0 || client < 0 || unconnected < 0 || connected < 0 || routing < 0 ||
        socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) || close(routing)) return 1;
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof(address);
    if (bind(listener, (const void *)&address, length) || getsockname(listener, (void *)&address, &length) ||
        listen(listener, 2) || connect(client, (const void *)&address, length) || write(client, "t", 1) != 1)
        return 1;
    address.sin_port = 0;
    if (bind(unconnected, (const void *)&address, length) || getsockname(unconnected, (void *)&address, &length) ||
        connect(connected, (const void *)&address, length) || send(connected, "u", 1, 0) != 1 ||
        getsockname(connected, (void *)&address, &length) ||
        sendto(unconnected, "c", 1, 0, (const void *)&address, length) != 1 || send(pair[0], "l", 1, 0) != 1)
        return 1;
    if (dup2(listener, INBOUND_LISTENER) < 0 || dup2(unconnected, INBOUND_UNCONNECTED) < 0 ||
        dup2(connected, INBOUND_CONNECTED) < 0 || dup2(pair[1], INBOUND_LOCAL_PAIR) < 0)
        return 1;
    execl("/namespace-child", "namespace-child", "inbound-policy", (char *)NULL);
    return 1;
}

static int verify_inbound_policy(void) {
    if (listen(INBOUND_LISTENER, 2) != -1 || errno != EPERM ||
        socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE) != -1 || errno != EPERM)
        return 1;
    int option = 1;
    socklen_t option_size = sizeof(option);
    if (setsockopt(INBOUND_CONNECTED, SOL_SOCKET, SO_REUSEADDR, &option, sizeof(option)) != -1 || errno != EPERM ||
        getsockopt(INBOUND_CONNECTED, SOL_SOCKET, SO_REUSEADDR, &option, &option_size) != -1 || errno != EPERM)
        return 1;
    char byte;
    struct iovec iov = {.iov_base = &byte, .iov_len = 1};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
    if (recv(INBOUND_UNCONNECTED, &byte, 1, MSG_PEEK) != -1 || errno != EPERM ||
        recvmsg(INBOUND_UNCONNECTED, &msg, MSG_PEEK) != -1 || errno != EPERM ||
        read(INBOUND_UNCONNECTED, &byte, 1) != 1 || byte != 'u' ||
        recv(INBOUND_CONNECTED, &byte, 1, 0) != 1 || byte != 'c' ||
        recv(INBOUND_LOCAL_PAIR, &byte, 1, 0) != 1 || byte != 'l')
        return 1;
    int accepted = accept(INBOUND_LISTENER, NULL, NULL);
    if (accepted < 0 || read(accepted, &byte, 1) != 1 || byte != 't' || close(accepted)) return 1;
    puts("Inherited sockets preserve Darwin receive rules through Linux exec");
    return 0;
}

static int verify_network_policy(void) {
    struct sockaddr_un allowed = {.sun_family = AF_UNIX, .sun_path = "policy-listen"};
    struct sockaddr_un denied = {.sun_family = AF_UNIX, .sun_path = "policy-listen-denied"};
    struct sockaddr_un alias = {.sun_family = AF_UNIX, .sun_path = "policy-alias"};
    struct sockaddr_un blocked_bind = {.sun_family = AF_UNIX, .sun_path = "policy-bind-denied"};
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    int other = socket(AF_UNIX, SOCK_STREAM, 0);
    int client = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0 || other < 0 || client < 0 ||
        bind(other, (const void *)&blocked_bind, sizeof(blocked_bind)) != -1 || errno != EPERM ||
        bind(other, (const void *)&denied, sizeof(denied)) || listen(other, 1) ||
        bind(listener, (const void *)&allowed, sizeof(allowed)) || listen(listener, 1) ||
        connect(client, (const void *)&denied, sizeof(denied)) != -1 || errno != EPERM ||
        symlink(allowed.sun_path, alias.sun_path) || connect(client, (const void *)&alias, sizeof(alias))) return 1;
    char byte;
    int accepted = accept(listener, NULL, NULL);
    if (accepted < 0 || write(client, "x", 1) != 1 || read(accepted, &byte, 1) != 1 || byte != 'x' ||
        close(client) || close(accepted) || close(listener)) return 1;
    client = socket(AF_UNIX, SOCK_STREAM, 0);
    if (client < 0 || unlink(allowed.sun_path) || symlink(denied.sun_path, allowed.sun_path) ||
        connect(client, (const void *)&allowed, sizeof(allowed)) != -1 || errno != EPERM || close(client) ||
        close(other)) return 1;

    int packet = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    const struct sockaddr_un abstract = {.sun_family = AF_UNIX, .sun_path = "\0vmia-policy"};
    if (packet < 0 || connect(packet, (const void *)&abstract, sizeof(abstract)) != -1 || errno != EPERM ||
        close(packet)) return 1;

    const struct sockaddr_in loopback = {
        .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };
    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    struct iovec iov = {.iov_base = &byte, .iov_len = 1};
    struct msghdr msg = {.msg_name = (void *)&loopback, .msg_namelen = sizeof(loopback),
                         .msg_iov = &iov, .msg_iovlen = 1};
    return udp < 0 || connect(udp, (const void *)&loopback, sizeof(loopback)) != -1 || errno != EPERM ||
           sendto(udp, &byte, 1, 0, (const void *)&loopback, sizeof(loopback)) != -1 || errno != EPERM ||
           sendmsg(udp, &msg, 0) != -1 || errno != EPERM || close(udp);
}

static int verify_mounts(void) {
    int fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
    if (fd < 0) return 1;
    char options[96];
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=%u,group_id=%u", fd, getuid(), getgid());
    if (mount("vmia", "mount-blocked", "fuse", 0, options) != -1 || errno != EPERM ||
        mount("vmia", "mount-alias", "fuse", 0, options) != -1 || errno != EPERM ||
        mount("vmia", "mount-allowed", "fuse", 0, options) ||
        umount2("mount-allowed", MNT_DETACH) || close(fd)) return 1;

    fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
    if (fd < 0) return 1;
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=%u,group_id=%u", fd, getuid(), getgid());
    return mount("vmia", "unmount-blocked", "fuse", 0, options) ||
           umount2("unmount-blocked", MNT_DETACH) != -1 || errno != EPERM || close(fd);
}

static int verify_process_info_policy(void) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/status", getppid());
    if (open(path, O_RDONLY) != -1 || errno != EPERM ||
        open("/proc/self/stat", O_RDONLY) != -1 || errno != EPERM ||
        open("/proc/self/fdinfo/1", O_RDONLY) != -1 || errno != EPERM ||
        readlink("/proc/self/fd/1", path, sizeof(path)) != -1 || errno != EPERM ||
        prctl(PR_SET_NAME, "vmia-sandbox", 0, 0, 0) != -1 || errno != EPERM) return 1;
    int status = open("/proc/self/status", O_RDONLY);
    DIR *proc = opendir("/proc");
    if (status < 0 || close(status) || !proc) return 1;
    int listed = 0;
    for (struct dirent *entry; (entry = readdir(proc));)
        if (entry->d_name[0] >= '0' && entry->d_name[0] <= '9') listed = 1;
    return closedir(proc) || listed;
}

static int verify_link_address_policy(void) {
    char address[32] = {0};
    int sys = open("/sys/class/net/eth0/address", O_RDONLY);
    if (sys < 0 || read(sys, address, sizeof(address)) != 18 || close(sys) ||
        strcmp(address, "02:00:00:00:00:00\n")) return 1;
    struct ifreq interface = {.ifr_name = "eth0"};
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    return sock < 0 || ioctl(sock, SIOCGIFHWADDR, &interface) || close(sock) ||
           memcmp(interface.ifr_hwaddr.sa_data, (const char[6]){2}, 6);
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "inbound-start")) return prepare_inbound_sockets();
    if (argc >= 2 && !strcmp(argv[1], "inbound-check")) return verify_inbound_policy();
    if (verify_process_info_policy()) return 9;
    if (verify_link_address_policy()) return 10;
    if (verify_network_policy()) {
        perror("Darwin sandbox on Linux sockets");
        return 7;
    }
    if (verify_mounts()) {
        perror("Darwin sandbox on Linux mount namespace");
        return 5;
    }
    if (kill(getpid(), 0) || kill(getppid(), 0) != -1 || errno != EPERM) return 4;
    if (verify_sysv_denied()) return 6;
    // A denied Darwin PTY extension does not deny opening the guest device.
    int terminal = open("/dev/ptmx", O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (terminal < 0 || close(terminal) ||
        open("/dev/pts/ptmx", O_RDWR | O_NOCTTY | O_NONBLOCK) != -1 || errno != EPERM) return 8;
    int fd = open("write-blocked/keep", O_RDONLY);
    if (fd < 0 || mmap(NULL, (size_t)getpagesize(), PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0) != MAP_FAILED ||
        errno != EPERM || close(fd)) return 1;
    struct timespec times[2] = {{600000, 0}, {600000, 0}};
    fd = open("metadata-blocked/linux-keep", O_RDONLY);
    struct winsize size = {0};
    if (fd < 0 || futimens(fd, times) != -1 || errno != EPERM ||
        ioctl(fd, TIOCSWINSZ, &size) != -1 || errno != EPERM || close(fd)) return 1;
    if (execl("/parent", "parent", (char *)NULL) != -1 || errno != EPERM) return 2;
    if (getxattr("/vmia-xattr-open", "com.example.vmia.attribute", NULL, 0) != 6 ||
        getxattr("/vmia-xattr-restricted", "com.example.vmia.attribute", NULL, 0) != -1 || errno != EPERM)
        return 3;
    fd = open("/vmia-xattr-open", O_RDONLY);
    if (fd < 0 || fsetxattr(fd, "system.posix_acl_access", "x", 1, XATTR_CREATE) != -1 || errno != EPERM ||
        fremovexattr(fd, "system.posix_acl_default") != -1 || errno != EPERM || close(fd)) return 3;
    fd = open("/vmia-xattr-restricted", O_RDONLY);
    if (fd < 0 ||
        setxattr("/vmia-xattr-alias", "com.example.vmia.attribute", "x", 1, XATTR_REPLACE) != -1 ||
        errno != EPERM ||
        removexattr("/vmia-xattr-pattern", "com.example.vmia.attribute") != -1 || errno != EPERM ||
        fremovexattr(fd, "com.example.vmia.attribute") != -1 || errno != EPERM || close(fd)) return 3;
    return utimensat(AT_FDCWD, "metadata-blocked/linux-keep", times, 0) != -1 || errno != EPERM ||
           unlink("blocked/keep") != -1 || errno != EPERM ||
           open("create-blocked/linux-new", O_CREAT | O_WRONLY, 0600) != -1 || errno != EPERM ||
           open("write-blocked/keep", O_WRONLY) != -1 || errno != EPERM ||
           truncate("write-blocked/keep", 0) != -1 || errno != EPERM ||
           chmod("metadata-blocked/linux-keep", 0644) != -1 || errno != EPERM ||
           chown("metadata-blocked/linux-keep", -1, -1) != -1 || errno != EPERM;
}

#endif
