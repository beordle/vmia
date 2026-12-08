// The launcher's side of the guest's host directories (rootfs.h).

#include "rootfs.h"
#include "abi/darwin/macho.h"
#include "abi/darwin/sandbox.h"
#include "abi/darwin/wire.h"
#include "host/posix/errno_map.h"
#include "../posix/host_file.h"

#include <errno.h>
#include <fcntl.h>
#include <removefile.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

static int failure(void) { return -linux_errno_from_posix(errno); }

// An attribute on the private copy stays with the inode and is shared by all guest workers.
// The broker never applies native file flags to a host directory.
static const char DIRECTORY_FLAGS_ATTRIBUTE[] = "user.vmia.dirflags";
static const char STORAGE_LABEL_ATTRIBUTE[] = "user.vmia.rootless";

static int read_dir_flags(int fd, uint32_t *flags) {
    uint32_t value;
    ssize_t size = fgetxattr(fd, DIRECTORY_FLAGS_ATTRIBUTE, &value, sizeof(value), 0, 0);
    if (size < 0) {
        if (errno != ENOATTR && errno != ENOTSUP && errno != EOPNOTSUPP) return failure();
        value = 0;
    } else if (size != (ssize_t)sizeof(value) || (value & ~(KERNEL_FILE_NOUNLINK | KERNEL_FILE_DATAVAULT))) {
        return -LINUX_EIO;
    }
    *flags = value;
    return 0;
}

static int write_dir_flags(int fd, uint32_t value) {
    if (value & ~(KERNEL_FILE_NOUNLINK | KERNEL_FILE_DATAVAULT)) return -LINUX_EINVAL;
    if (value) return fsetxattr(fd, DIRECTORY_FLAGS_ATTRIBUTE, &value, sizeof(value), 0, 0) ? failure() : 0;
    // A guest root process may clear a plain flag. A storage-labelled directory is protected.
    if (fgetxattr(fd, STORAGE_LABEL_ATTRIBUTE, NULL, 0, 0, 0) >= 0) return -LINUX_EPERM;
    if (errno != ENOATTR) return failure();
    return fremovexattr(fd, DIRECTORY_FLAGS_ATTRIBUTE, 0) && errno != ENOATTR ? failure() : 0;
}

enum { MAXIMUM_BOOT_CODE = 16 * 1024 * 1024 };
static const char APPLE_PLATFORM_REQUIREMENT[] = "-R=anchor apple and !(platform = 0)";

static int copy_code(int source, int copy, size_t maximum, uint8_t *digest) {
    struct stat status;
    if (fstat(source, &status) || !S_ISREG(status.st_mode) || status.st_size <= 0 ||
        (uint64_t)status.st_size > maximum)
        return -1;
    Sha256 hash;
    if (digest) sha256_init(&hash);
    unsigned char bytes[16384];
    size_t remaining = (size_t)status.st_size;
    while (remaining) {
        off_t offset = status.st_size - (off_t)remaining;
        ssize_t count = pread(source, bytes, remaining < sizeof(bytes) ? remaining : sizeof(bytes), offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return -1;
        for (size_t at = 0; at < (size_t)count;) {
            ssize_t written = write(copy, bytes + at, (size_t)count - at);
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) return -1;
            at += (size_t)written;
        }
        if (digest) sha256_update(&hash, bytes, (size_t)count);
        remaining -= (size_t)count;
    }
    if (digest) sha256_final(&hash, digest);
    return 0;
}

static int check_code_signature(char *path, const char *requirement) {
    char *argv[] = {"/usr/bin/codesign", "--verify", "--strict", "--all-architectures", (char *)requirement,
                    path, NULL};
    char *env[] = {NULL};
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions)) return 0;
    int error = posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
    if (!error && !getenv("ELFRUN_TRACE"))
        error = posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
    pid_t child;
    if (!error) error = posix_spawn(&child, argv[0], &actions, NULL, argv, env);
    posix_spawn_file_actions_destroy(&actions);
    if (error) return 0;
    int status;
    pid_t waited;
    do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
    return waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static int sealed_code_source(int fd);

static int verify_open_code(const Rootfs *fs, int source, const char *requirement, size_t maximum, uint8_t *digest) {
    if (!fs->scratch[0]) return 0;
    // Validate the same private copy that we hash. The selected rootfs cannot race verification
    // by changing the source between the signature check and the measurement.
    char temporary[sizeof(fs->scratch) + sizeof("/code.XXXXXX")];
    snprintf(temporary, sizeof(temporary), "%s/code.XXXXXX", fs->scratch);
    int fd = mkstemp(temporary);
    int valid = 0;
    if (fd >= 0) {
        int copied = copy_code(source, fd, maximum, digest);
        if (!close(fd) && !copied) {
            valid = check_code_signature(temporary, requirement);
            // App/XPC/framework bundles bind Info.plist and CodeResources in their CodeDirectory,
            // so a standalone copy cannot verify. On a read-only APFS-sealed volume the source path
            // is immutable, so verifying the sealed path (matching st_dev/st_ino) is race-free.
            if (!valid && sealed_code_source(source)) {
                char sealed_path[PATH_MAX];
                struct stat src_st, path_st;
                if (fcntl(source, F_GETPATH, sealed_path) == 0 && !fstat(source, &src_st) &&
                    !stat(sealed_path, &path_st) && src_st.st_dev == path_st.st_dev &&
                    src_st.st_ino == path_st.st_ino)
                    valid = check_code_signature(sealed_path, requirement);
            }
        }
        unlink(temporary);
    }
    return valid;
}

static int verify_boot_executable(Rootfs *fs, const char *path, const char *requirement,
                                  uint8_t digest[SHA256_DIGEST_BYTES]) {
    DirFs *lower = &fs->mounts[ROOT_MOUNT].dir;
    KernelOpened opened;
    if (dir_fs_ops.open(lower, dir_fs_root(lower), path, KOPEN_NOFOLLOW | KOPEN_NONBLOCK, 0, NULL, &opened)) return 0;
    int valid = verify_open_code(fs, host_file_fd(&opened.resource), requirement, MAXIMUM_BOOT_CODE, digest);
    guest_resource_close(opened.resource);
    return valid;
}

static int sealed_code_source(int fd) {
    struct statfs filesystem;
    if (fstatfs(fd, &filesystem) || !(filesystem.f_flags & MNT_RDONLY)) return 0;
    struct attrlist query = {.bitmapcount = ATTR_BIT_MAP_COUNT, .volattr = ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES};
    struct { uint32_t size; vol_capabilities_attr_t volume; } attributes;
    if (fgetattrlist(fd, &query, &attributes, sizeof(attributes), 0) || attributes.size != sizeof(attributes))
        return 0;
    return (attributes.volume.valid[VOL_CAPABILITIES_FORMAT] &
            attributes.volume.capabilities[VOL_CAPABILITIES_FORMAT] & VOL_CAP_FMT_SEALED) != 0;
}

static int verify_library_text(const Rootfs *fs, int fd, uint64_t offset, size_t length) {
    // The caller established that this retained fd is on the sealed lower root. Its
    // text layout and the private copy examined by codesign refer to the same bytes.
    struct stat status;
    if (fstat(fd, &status) || !S_ISREG(status.st_mode) || status.st_size <= 0 ||
        (uint64_t)status.st_size > SIZE_MAX) return 0;
    size_t size = (size_t)status.st_size;
    void *bytes = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (bytes == MAP_FAILED) return 0;
    int text = darwin_macho_library_text(bytes, size, offset, length);
    munmap(bytes, size);
    return text && verify_open_code(fs, fd, APPLE_PLATFORM_REQUIREMENT, size, NULL);
}

static int prepare_darwin_boot_code(Rootfs *fs) {
    static const char requirement[] = "-R=identifier \"com.apple.dirhelper\" and anchor apple and "
                                      "entitlement[\"com.apple.rootless.storage.folders\"] exists";
    DarwinBootCode code = {0};
    if (!verify_boot_executable(fs, "usr/libexec/dirhelper", requirement, code.dirhelper) ||
        !verify_boot_executable(fs, "usr/lib/dyld", "-R=anchor apple", code.dyld)) return 0;
    code.verified = 1;
    fs->boot_code = code;
    return 1;
}

static int write_upper_file(int upper, const char *path, const char *content) {
    int fd = openat(upper, path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    size_t remaining = strlen(content), at = 0;
    while (remaining) {
        ssize_t written = write(fd, content + at, remaining);
        if (written < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return -1;
        }
        at += (size_t)written;
        remaining -= (size_t)written;
    }
    return close(fd);
}

static void xml_escape_copy(char *dst, size_t cap, const char *src) {
    size_t out = 0;
    for (; *src && out + 6 < cap; ++src) {
        if (*src == '&') { memcpy(dst + out, "&amp;", 5); out += 5; }
        else if (*src == '<') { memcpy(dst + out, "&lt;", 4); out += 4; }
        else if (*src == '>') { memcpy(dst + out, "&gt;", 4); out += 4; }
        else dst[out++] = *src;
    }
    dst[out] = 0;
}

static int valid_account_name(const char *name) {
    if (!name || !*name || !strcmp(name, ".") || !strcmp(name, "..")) return 0;
    for (const char *p = name; *p; ++p)
        if (*p == '/' || *p == '\\' || (unsigned char)*p < 0x21) return 0;
    return 1;
}

static char *read_lower_text(DirFs *lower_dir, const char *relpath, size_t *out_len) {
    KernelOpened opened;
    if (dir_fs_ops.open(lower_dir, dir_fs_root(lower_dir), relpath, KOPEN_RDONLY, 0, NULL, &opened)) return NULL;
    size_t cap = 65536, len = 0;
    char *buf = malloc(cap + 1);
    if (!buf) { guest_resource_close(opened.resource); return NULL; }
    while (len < cap) {
        int64_t n = opened.resource.ops->read(opened.resource.metadata, buf + len, cap - len, (int64_t)len);
        if (n <= 0) break;
        len += (size_t)n;
    }
    guest_resource_close(opened.resource);
    buf[len] = 0;
    if (out_len) *out_len = len;
    return buf;
}

static int seed_darwin_dslocal(DirFs *lower_dir, int upper) {
    const char *dirs[] = {
        "private/var/db/dslocal",
        "private/var/db/dslocal/nodes",
        "private/var/db/dslocal/nodes/Default",
        "private/var/db/dslocal/nodes/Default/users",
        "private/var/db/dslocal/nodes/Default/groups",
        "private/var/db/dslocal/nodes/Default/aliases",
        "private/var/db/dslocal/nodes/Default/computergroups",
        "private/var/db/dslocal/nodes/Default/computers",
        "private/var/db/dslocal/nodes/Default/config",
        "private/var/db/dslocal/nodes/Default/networks",
        "private/var/db/dslocal/nodes/Default/sharepoints",
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i)
        if (mkdirat(upper, dirs[i], 0755) && errno != EEXIST) return -1;
    int marker = openat(upper, "private/var/db/dslocal/nodes/Default/.wh..wh..opq",
                        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (marker < 0 || close(marker)) return -1;

    // Project all system accounts from lower /private/etc/passwd into dslocal/nodes/Default/users/.
    int seeded_users = 0;
    char *passwd = read_lower_text(lower_dir, "private/etc/passwd", NULL);
    if (passwd) {
        for (char *line = passwd; line && *line; ) {
            char *nl = strchr(line, '\n');
            if (nl) *nl = 0;
            char *next = nl ? nl + 1 : NULL;
            if (*line && *line != '#') {
                char *f[7] = {0};
                char *p = line;
                int nf = 0;
                while (nf < 7) {
                    f[nf++] = p;
                    char *colon = strchr(p, ':');
                    if (!colon) break;
                    *colon = 0;
                    p = colon + 1;
                }
                if (nf == 7 && valid_account_name(f[0])) {
                    char path[256], realname[256], body[1536];
                    uint32_t uid_u = (uint32_t)strtol(f[2], NULL, 10);
                    xml_escape_copy(realname, sizeof(realname), f[4]);
                    snprintf(path, sizeof(path), "private/var/db/dslocal/nodes/Default/users/%s.plist", f[0]);
                    snprintf(body, sizeof(body),
                             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                             "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                             "<plist version=\"1.0\">\n<dict>\n"
                             "  <key>name</key><array><string>%s</string></array>\n"
                             "  <key>uid</key><array><string>%s</string></array>\n"
                             "  <key>gid</key><array><string>%s</string></array>\n"
                             "  <key>home</key><array><string>%s</string></array>\n"
                             "  <key>shell</key><array><string>%s</string></array>\n"
                             "  <key>realname</key><array><string>%s</string></array>\n"
                             "  <key>generateduid</key><array><string>FFFFEEEE-DDDD-CCCC-BBBB-AAAA%08X</string></array>\n"
                             "</dict>\n</plist>\n",
                             f[0], f[2], f[3], f[5], f[6], realname, uid_u);
                    if (!write_upper_file(upper, path, body)) ++seeded_users;
                }
            }
            line = next;
        }
        free(passwd);
    }
    if (!seeded_users) {
        static const struct { const char *name, *uid, *gid, *home, *shell, *realname, *uuid; } users[] = {
            {"root", "0", "0", "/var/root", "/bin/sh", "System Administrator", "FFFFEEEE-DDDD-CCCC-BBBB-AAAA00000000"},
            {"daemon", "1", "1", "/var/root", "/usr/bin/false", "System Services", "FFFFEEEE-DDDD-CCCC-BBBB-AAAA00000001"},
            {"nobody", "-2", "-2", "/var/empty", "/usr/bin/false", "Unprivileged User", "FFFFEEEE-DDDD-CCCC-BBBB-AAAAFFFFFFFE"},
            {"_windowserver", "88", "88", "/var/empty", "/usr/bin/false", "WindowServer", "FFFFEEEE-DDDD-CCCC-BBBB-AAAA00000058"},
        };
        for (size_t i = 0; i < sizeof(users) / sizeof(users[0]); ++i) {
            char path[256], body[1024];
            snprintf(path, sizeof(path), "private/var/db/dslocal/nodes/Default/users/%s.plist", users[i].name);
            snprintf(body, sizeof(body),
                     "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                     "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                     "<plist version=\"1.0\">\n<dict>\n"
                     "  <key>name</key><array><string>%s</string></array>\n"
                     "  <key>uid</key><array><string>%s</string></array>\n"
                     "  <key>gid</key><array><string>%s</string></array>\n"
                     "  <key>home</key><array><string>%s</string></array>\n"
                     "  <key>shell</key><array><string>%s</string></array>\n"
                     "  <key>realname</key><array><string>%s</string></array>\n"
                     "  <key>generateduid</key><array><string>%s</string></array>\n"
                     "</dict>\n</plist>\n",
                     users[i].name, users[i].uid, users[i].gid, users[i].home, users[i].shell, users[i].realname, users[i].uuid);
            if (write_upper_file(upper, path, body)) return -1;
        }
    }

    // Seed a standard loginable user (uid=501, gid=20 staff) so LoginUIKit's UserController
    // has a real console user account alongside /private/etc/passwd's system accounts.
    {
        static const char user501[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\">\n<dict>\n"
            "  <key>name</key><array><string>vmia</string></array>\n"
            "  <key>uid</key><array><string>501</string></array>\n"
            "  <key>gid</key><array><string>20</string></array>\n"
            "  <key>home</key><array><string>/Users/vmia</string></array>\n"
            "  <key>shell</key><array><string>/bin/zsh</string></array>\n"
            "  <key>realname</key><array><string>VMIA User</string></array>\n"
            "  <key>passwd</key><array><string>********</string></array>\n"
            "  <key>authentication_authority</key><array><string>;ShadowHash;HASHLIST:&lt;SALTED-SHA512-PBKDF2&gt;</string></array>\n"
            "  <key>generateduid</key><array><string>FFFFEEEE-DDDD-CCCC-BBBB-AAAA000001F5</string></array>\n"
            "</dict>\n</plist>\n";
        (void)write_upper_file(upper, "private/var/db/dslocal/nodes/Default/users/vmia.plist", user501);
        const char *u501_dirs[] = {"Users", "Users/vmia", "Users/vmia/Library",
                                   "Users/vmia/Library/Preferences", "Users/vmia/Library/Caches"};
        for (size_t i = 0; i < sizeof(u501_dirs) / sizeof(u501_dirs[0]); ++i)
            (void)mkdirat(upper, u501_dirs[i], 0755);
    }

    // Project all system groups from lower /private/etc/group into dslocal/nodes/Default/groups/.
    int seeded_groups = 0;
    char *group = read_lower_text(lower_dir, "private/etc/group", NULL);
    if (group) {
        for (char *line = group; line && *line; ) {
            char *nl = strchr(line, '\n');
            if (nl) *nl = 0;
            char *next = nl ? nl + 1 : NULL;
            if (*line && *line != '#') {
                char *f[4] = {0};
                char *p = line;
                int nf = 0;
                while (nf < 4) {
                    f[nf++] = p;
                    char *colon = strchr(p, ':');
                    if (!colon) break;
                    *colon = 0;
                    p = colon + 1;
                }
                if (nf >= 3 && valid_account_name(f[0])) {
                    char path[256], body[1536];
                    uint32_t gid_u = (uint32_t)strtol(f[2], NULL, 10);
                    snprintf(path, sizeof(path), "private/var/db/dslocal/nodes/Default/groups/%s.plist", f[0]);
                    snprintf(body, sizeof(body),
                             "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                             "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                             "<plist version=\"1.0\">\n<dict>\n"
                             "  <key>name</key><array><string>%s</string></array>\n"
                             "  <key>gid</key><array><string>%s</string></array>\n"
                             "  <key>generateduid</key><array><string>ABCDEFAB-CDEF-ABCD-EFAB-CDEF%08X</string></array>\n"
                             "</dict>\n</plist>\n",
                             f[0], f[2], gid_u);
                    if (!write_upper_file(upper, path, body)) ++seeded_groups;
                }
            }
            line = next;
        }
        free(group);
    }
    if (!seeded_groups) {
        static const struct { const char *name, *gid, *uuid; } groups[] = {
            {"wheel", "0", "ABCDEFAB-CDEF-ABCD-EFAB-CDEF00000000"},
            {"daemon", "1", "ABCDEFAB-CDEF-ABCD-EFAB-CDEF00000001"},
            {"staff", "20", "ABCDEFAB-CDEF-ABCD-EFAB-CDEF00000014"},
            {"_windowserver", "88", "ABCDEFAB-CDEF-ABCD-EFAB-CDEF00000058"},
            {"nogroup", "-1", "ABCDEFAB-CDEF-ABCD-EFAB-CDEFFFFFFFFF"},
        };
        for (size_t i = 0; i < sizeof(groups) / sizeof(groups[0]); ++i) {
            char path[256], body[1024];
            snprintf(path, sizeof(path), "private/var/db/dslocal/nodes/Default/groups/%s.plist", groups[i].name);
            snprintf(body, sizeof(body),
                     "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                     "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                     "<plist version=\"1.0\">\n<dict>\n"
                     "  <key>name</key><array><string>%s</string></array>\n"
                     "  <key>gid</key><array><string>%s</string></array>\n"
                     "  <key>generateduid</key><array><string>%s</string></array>\n"
                     "</dict>\n</plist>\n",
                     groups[i].name, groups[i].gid, groups[i].uuid);
            if (write_upper_file(upper, path, body)) return -1;
        }
    }
    return 0;
}

static int ensure_upper_dir(int upper, const char *path, mode_t mode) {
    return mkdirat(upper, path, mode) && errno != EEXIST ? -1 : 0;
}

static int ensure_upper_marker(int upper, const char *path) {
    int fd = openat(upper, path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    return fd < 0 || close(fd) ? -1 : 0;
}

static int seed_opaque_if_inaccessible(DirFs *lower_dir, int upper, const char *const *parents, size_t nparents,
                                       const char *target) {
    KernelOpened opened;
    int err = dir_fs_ops.open(lower_dir, dir_fs_root(lower_dir), target, KOPEN_DIRECTORY | KOPEN_NOFOLLOW, 0,
                              NULL, &opened);
    if (!err) {
        guest_resource_close(opened.resource);
        return 0;
    }
    if (err != -LINUX_EACCES && err != -LINUX_EPERM) return 0;
    for (size_t i = 0; i < nparents; ++i)
        if (ensure_upper_dir(upper, parents[i], 0755)) return -1;
    if (ensure_upper_dir(upper, target, 0755)) return -1;
    char marker_path[ROOTFS_PATH_MAX];
    snprintf(marker_path, sizeof(marker_path), "%s/.wh..wh..opq", target);
    return ensure_upper_marker(upper, marker_path);
}

static int prepare_darwin_upper(Rootfs *fs, int upper) {
    const RootfsNode lower = {.fd = -1, .mount = ROOT_MOUNT};
    const char cache[] = "System/Library/dyld";
    const char cryptex[] = "/System/Cryptexes/OS/System/Library/dyld";
    if (rootfs_exists(fs, lower, cache) == ENOENT && !rootfs_exists(fs, lower, cryptex + 1)) {
        if (ensure_upper_dir(upper, "System", 0755) || ensure_upper_dir(upper, "System/Library", 0755) ||
            (symlinkat(cryptex, upper, cache) && errno != EEXIST)) return -1;
    }
    // tzinit needs an upper directory from which to replace its data-volume links.
    const char *directories[] = {"private", "private/var", "private/var/db", "private/var/db/timezone",
                                 "private/var/folders", "private/var/root", "private/var/root/Library",
                                 "private/var/root/Library/Preferences", "private/var/root/Library/Caches"};
    for (size_t i = 0; i < sizeof(directories) / sizeof(directories[0]); ++i)
        if (ensure_upper_dir(upper, directories[i], 0755)) return -1;
    // Apple userspace recreates the instance's temporary and cache directories here.
    if (ensure_upper_marker(upper, "private/var/folders/.wh..wh..opq")) return -1;
    // On an unprivileged host rootfs, /private/var/root is mode 0750 root:wheel.
    // Provide an opaque upper directory so root daemons (runningboardd, cfprefsd, loginwindow) can access HOME.
    if (ensure_upper_marker(upper, "private/var/root/.wh..wh..opq")) return -1;
    // On an unprivileged host rootfs, /private/var/db/auth.db* is mode 0600 root:wheel.
    // Whiteout only if guest authd has not already created its own auth.db in a persistent upper.
    if (faccessat(upper, "private/var/db/auth.db", F_OK, 0) != 0) {
        const char *authdb_wh[] = {"private/var/db/.wh.auth.db", "private/var/db/.wh.auth.db-shm",
                                   "private/var/db/.wh.auth.db-wal"};
        for (size_t i = 0; i < sizeof(authdb_wh) / sizeof(authdb_wh[0]); ++i)
            if (ensure_upper_marker(upper, authdb_wh[i])) return -1;
    } else {
        // Remove any stale SQLite dotlock directory left behind if a previous boot was killed.
        (void)unlinkat(upper, "private/var/db/auth.db.lock", AT_REMOVEDIR);
    }
    // On an unprivileged host rootfs, /private/var/db/dslocal/nodes/Default is mode 0600 root:wheel.
    // Provide an opaque upper directory with standard system accounts so opendirectoryd can serve queries.
    DirFs *lower_dir = &fs->mounts[ROOT_MOUNT].dir;
    if (faccessat(upper, "private/var/db/dslocal/nodes/Default/.wh..wh..opq", F_OK, 0) != 0) {
        KernelOpened dslocal;
        int dslocal_err = dir_fs_ops.open(lower_dir, dir_fs_root(lower_dir),
                                          "private/var/db/dslocal/nodes/Default", KOPEN_DIRECTORY | KOPEN_NOFOLLOW, 0,
                                          NULL, &dslocal);
        if (!dslocal_err) guest_resource_close(dslocal.resource);
        else if (dslocal_err == -LINUX_EACCES && seed_darwin_dslocal(lower_dir, upper)) return -1;
    }
    // Isolate host-restricted system daemon state directories into opaque upper directories
    // so guest tccd and securityagent can manage their own databases cleanly.
    const char *tcc_parents[] = {"Library", "Library/Application Support"};
    if (seed_opaque_if_inaccessible(lower_dir, upper, tcc_parents, 2, "Library/Application Support/com.apple.TCC"))
        return -1;
    const char *sa_parents[] = {"private", "private/var", "private/var/db"};
    if (seed_opaque_if_inaccessible(lower_dir, upper, sa_parents, 3, "private/var/db/securityagent"))
        return -1;
    // Isolate /private/var/db/mds/system so guest securityd creates its own clean MDS lock/db
    // instead of colliding with live host .fl* lockfiles on the lower layer.
    if (ensure_upper_dir(upper, "private/var/db/mds", 0755) ||
        ensure_upper_dir(upper, "private/var/db/mds/system", 0755) ||
        ensure_upper_marker(upper, "private/var/db/mds/system/.wh..wh..opq"))
        return -1;
    // Isolate /private/var/protected/{trustd,sfanalytics} so guest trustd (uid 282) creates its own
    // SQLite caches instead of blocking on host live trustd's WAL locks or SIP-protected private/.
    if (ensure_upper_dir(upper, "private/var/protected", 0755) ||
        ensure_upper_dir(upper, "private/var/protected/trustd", 0777) ||
        ensure_upper_dir(upper, "private/var/protected/trustd/private", 0777) ||
        ensure_upper_dir(upper, "private/var/protected/trustd/SupplementalsAssets", 0777) ||
        ensure_upper_dir(upper, "private/var/protected/sfanalytics", 0777) ||
        ensure_upper_marker(upper, "private/var/protected/trustd/.wh..wh..opq") ||
        ensure_upper_marker(upper, "private/var/protected/sfanalytics/.wh..wh..opq"))
        return -1;
    return 0;
}

int rootfs_init(Rootfs *fs, const RootfsConfig *config, const char *scratch_directory) {
    int boot_darwin = config->boot_darwin;
    const char *writable_root = getenv("ELFRUN_WRITABLE_ROOT"), *root_cache = getenv("ELFRUN_ROOT_CACHE");
    const char *upper = getenv("ELFRUN_ROOT_UPPER");
    int writable = !boot_darwin && (!upper || !*upper) &&
                   (config->writable_root || (writable_root && !strcmp(writable_root, "1")));
    *fs = (Rootfs){.mounts = {
        [ROOT_MOUNT] = {.prefix = "/", .writable = writable,
                        .immutable = !writable && root_cache && !strcmp(root_cache, "immutable")},
        [HOME_MOUNT] = {.prefix = "/root", .writable = 1},
        [TMP_MOUNT] = {.prefix = "/tmp", .writable = 1},
        [VOLUME_MOUNT] = {.prefix = fs->volume, .writable = config->volume_writable},
        [ROOT_UPPER_MOUNT] = {.prefix = "/", .writable = 1},
    }};
    const char *sources[ROOTFS_MOUNT_COUNT] = {
        config->root, config->home, NULL, config->volume, upper && *upper ? upper : NULL,
    };
    if (config->volume) {
        size_t length = config->volume_guest ? strlen(config->volume_guest) : 0;
        if (length < 2 || length >= sizeof(fs->volume) || config->volume_guest[0] != '/') {
            errno = EINVAL;
            return -1;
        }
        memcpy(fs->volume, config->volume_guest, length + 1);
    }
    char guest_tmp[sizeof(fs->scratch) + sizeof("/tmp")];
    char guest_upper[sizeof(fs->scratch) + sizeof("/upper")];
    if (!scratch_directory || !*scratch_directory) {
        strcpy(fs->scratch, "/private/tmp/elfrun-tmp.XXXXXX");
        if (!mkdtemp(fs->scratch)) {
            fs->scratch[0] = 0;
            return -1;
        }
        // The host directory stays private, while every guest UID can use /tmp.
        snprintf(guest_tmp, sizeof(guest_tmp), "%s/tmp", fs->scratch);
        if (mkdir(guest_tmp, 0700) || chmod(guest_tmp, 01777)) {
            int error = errno;
            rootfs_destroy(fs);
            errno = error;
            return -1;
        }
        scratch_directory = guest_tmp;
        if (boot_darwin && (!upper || !*upper)) {
            snprintf(guest_upper, sizeof(guest_upper), "%s/upper", fs->scratch);
            if (mkdir(guest_upper, 0755)) goto failed;
            sources[ROOT_UPPER_MOUNT] = guest_upper;
        }
    }
    sources[TMP_MOUNT] = scratch_directory;
    for (int mount = 0; mount < ROOTFS_MOUNT_COUNT; ++mount) {
        if (!sources[mount]) continue;
        // The user selects the directories, which may themselves be host symbolic links.
        int error = dir_fs_init(&fs->mounts[mount].dir, sources[mount], NULL);
        if (error) {
            rootfs_destroy(fs);
            errno = rootfs_host_error(error);
            return -1;
        }
        fs->mounts[mount].present = 1;
    }
    if (boot_darwin) {
        int fd = open(sources[ROOT_UPPER_MOUNT], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) goto failed;
        int error = prepare_darwin_upper(fs, fd) ? errno : 0;
        close(fd);
        if (error) { errno = error; goto failed; }
        int verified = prepare_darwin_boot_code(fs);
        if (getenv("ELFRUN_TRACE")) fprintf(stderr, "elfrun Darwin storage service code verification=%d\n", verified);
    }
    return 0;
failed: {
    int error = errno;
    rootfs_destroy(fs);
    errno = error;
    return -1;
}
}

int rootfs_boot_darwin(Rootfs *fs, const char *root) {
    RootfsConfig config = {.root = root, .boot_darwin = 1, .external_darwin_root = 1};
    return rootfs_init(fs, &config, NULL);
}

unsigned rootfs_darwin_sandbox_schema(const Rootfs *fs) {
    const RootfsMount *root = &fs->mounts[ROOT_MOUNT];
    if (!root->present || root->writable) return 0;
    KernelOpened opened;
    if (dir_fs_ops.open((void *)&root->dir, dir_fs_root(&root->dir),
                        "System/Library/CoreServices/SystemVersion.plist", KOPEN_NOFOLLOW | KOPEN_NONBLOCK, 0,
                        NULL, &opened))
        return 0;
    unsigned char bytes[4096], digest[SHA256_DIGEST_BYTES];
    ssize_t size = pread(host_file_fd(&opened.resource), bytes, sizeof(bytes), 0);
    guest_resource_close(opened.resource);
    if (size <= 0 || (size_t)size >= sizeof(bytes)) return 0;
    sha256(bytes, (size_t)size, digest);
    // Operation numbering was measured against the compiler from this rootfs build.
    static const uint8_t macos_25a362[] = {
        0xbf, 0x8c, 0x5f, 0x54, 0x35, 0xa8, 0x1a, 0x9b, 0x9e, 0x1c, 0x59, 0x98, 0xec, 0xa6, 0x64, 0xd5,
        0x8e, 0xdd, 0xf2, 0x51, 0xb6, 0xca, 0x4e, 0xa6, 0xe8, 0x48, 0x79, 0x1a, 0x21, 0xd4, 0xce, 0x6c,
    };
    return !memcmp(digest, macos_25a362, sizeof(digest)) ? DARWIN_SANDBOX_MACOS_25A362 : 0;
}

void rootfs_destroy(Rootfs *fs) {
    for (int mount = 0; mount < ROOTFS_MOUNT_COUNT; ++mount)
        if (fs->mounts[mount].present) dir_fs_destroy(&fs->mounts[mount].dir);
    if (fs->scratch[0]) removefile(fs->scratch, NULL, REMOVEFILE_RECURSIVE);
    fs->scratch[0] = 0;
}

static void *mount_fs(const Rootfs *fs, RootfsNode node) { return (void *)&fs->mounts[node.mount].dir; }

static KernelFsNode fs_node(const Rootfs *fs, RootfsNode node) {
    return node.fd < 0 ? dir_fs_root(&fs->mounts[node.mount].dir) : (KernelFsNode){.handle = (uintptr_t)node.fd};
}

static int write_dir_attribute(const Rootfs *fs, RootfsNode node, const RootfsRequest *request) {
    if (node.mount != ROOT_UPPER_MOUNT) return -LINUX_EOPNOTSUPP;
    if (node.fd < 0 || *request->paths[0] || request->flags > UINT32_MAX) return -LINUX_EINVAL;
    struct stat status;
    if (fstat(node.fd, &status)) return failure();
    if (!S_ISDIR(status.st_mode)) return -LINUX_ENOTDIR;
    if (!status.st_nlink) return -LINUX_ENOENT;
    if (request->mode == KERNEL_DIR_FILE_FLAGS) return write_dir_flags(node.fd, (uint32_t)request->flags);
    if (request->mode != KERNEL_DIR_STORAGE_LABEL ||
        (request->flags != KERNEL_STORAGE_LABEL_FOLDERS && request->flags != KERNEL_STORAGE_LABEL_DATAVAULT))
        return -LINUX_EOPNOTSUPP;
    if (!fs->boot_code.verified) return -LINUX_EPERM;
    char inside[ROOTFS_PATH_MAX];
    int error = dir_fs_ops.describe(mount_fs(fs, node), fs_node(fs, node), inside, sizeof(inside));
    if (error) return error;
    const char *directory = kernel_path_below(inside, "/private/var/folders");
    if (!directory || !*directory) return -LINUX_EPERM;
    const char *label = request->flags == KERNEL_STORAGE_LABEL_FOLDERS ? "folders" : "datavault";
    return fsetxattr(node.fd, STORAGE_LABEL_ATTRIBUTE, label, strlen(label), 0, 0) ? failure() : 0;
}

static int dir_flags_at(const Rootfs *fs, RootfsNode node, const char *path, int nofollow, uint32_t *flags) {
    *flags = 0;
    if (node.mount != ROOT_UPPER_MOUNT) return 0;
    KernelFsNode at = fs_node(fs, node);
    if (!*path) return read_dir_flags((int)at.handle, flags);
    KernelOpened opened;
    unsigned open_flags = KOPEN_PATH | KOPEN_DIRECTORY | (nofollow ? KOPEN_NOFOLLOW : 0);
    int error = dir_fs_ops.open(mount_fs(fs, node), at, path, open_flags, 0, NULL, &opened);
    if (error) return error;
    error = read_dir_flags(host_file_fd(&opened.resource), flags);
    guest_resource_close(opened.resource);
    return error;
}

static int allow_remove_dir(const Rootfs *fs, RootfsNode node, const char *path) {
    uint32_t flags;
    int error = dir_flags_at(fs, node, path, 1, &flags);
    if (error == -LINUX_ENOENT || error == -LINUX_ELOOP || error == -LINUX_ENOTDIR) return 0;
    if (error) return error;
    return flags & KERNEL_FILE_NOUNLINK ? -LINUX_EPERM : 0;
}

int rootfs_check_node(const Rootfs *fs, RootfsNode node) {
    if (node.mount < 0 || node.mount >= ROOTFS_MOUNT_COUNT || !fs->mounts[node.mount].present) return -LINUX_EINVAL;
    if (node.fd < 0) return 0;
    // The descriptor's path is below the mount's directory: describe says ENOENT otherwise.
    char inside[ROOTFS_PATH_MAX];
    return dir_fs_ops.describe(mount_fs(fs, node), fs_node(fs, node), inside, sizeof(inside));
}

// A whole path's result (KernelFsOps.open_whole, stat_whole) as the reply carries it.
static int whole_reply(int result, const KernelFsLink *link, RootfsReply *reply) {
    if (result != KERNEL_FS_WALK && result != KERNEL_FS_LINK) return result;
    reply->outcome = result;
    if (result == KERNEL_FS_LINK) memcpy(reply->path, link->target, link->length + 1);
    return 0;
}

// Opens `path` below `node` for the worker (ROOTFS_OPEN, or ROOTFS_OPEN_WHOLE in one call). The
// launcher answers one request at a time, so a FIFO opens without waiting for its other end; the
// worker sets the open file's flags as the guest asked. Devices and sockets in a guest's directory
// are not the host's to hand out.
static int open_entry(const Rootfs *fs, const RootfsRequest *request, RootfsReply *reply, int *file) {
    uint64_t kflags = request->flags;
    RootfsNode node = request->nodes[0];
    if (!fs->mounts[node.mount].writable &&
        ((kflags & KOPEN_ACCMODE) != KOPEN_RDONLY || (kflags & (KOPEN_CREAT | KOPEN_TRUNC))))
        return -LINUX_EROFS;
    if (request->paths[0] && !strcmp(request->paths[0], "launchd.plist")) {
        const char *override = getenv("ELFRUN_LAUNCHD_PLIST");
        if (override && *override) {
            int fd = open(override, O_RDONLY | O_CLOEXEC);
            if (fd >= 0) {
                *file = fd;
                return 0;
            }
        }
    }
    KernelOpened opened;
    int error;
    if (request->query == ROOTFS_OPEN_WHOLE) {
        KernelFsLink link;
        error = !dir_fs_ops.open_whole ? KERNEL_FS_WALK
                                       : dir_fs_ops.open_whole(mount_fs(fs, node), fs_node(fs, node), request->paths[0],
                                                               kflags | KOPEN_NONBLOCK, &opened, &link);
        if (error == KERNEL_FS_WALK || error == KERNEL_FS_LINK) return whole_reply(error, &link, reply);
    } else {
        error = dir_fs_ops.open(mount_fs(fs, node), fs_node(fs, node), request->paths[0], kflags | KOPEN_NONBLOCK,
                                request->mode, NULL, &opened);
    }
    if (error) return error;
    int fd = host_file_fd(&opened.resource);
    struct stat status;
    if (fstat(fd, &status)) error = failure();
    else if (!S_ISREG(status.st_mode) && !S_ISDIR(status.st_mode) && !S_ISFIFO(status.st_mode) &&
             !(S_ISLNK(status.st_mode) && (kflags & (KOPEN_PATH | KOPEN_NOFOLLOW)) == (KOPEN_PATH | KOPEN_NOFOLLOW)))
        error = -LINUX_EACCES;
    else if ((*file = fcntl(fd, F_DUPFD_CLOEXEC, 0)) < 0) error = failure();
    guest_resource_close(opened.resource);
    return error;
}

static int allow_list_contains(const char *allow, const char *name) {
    if (!strcmp(name, ".") || !strcmp(name, "..")) return 1;
    size_t nlen = strlen(name);
    for (const char *p = allow; *p;) {
        const char *comma = strchr(p, ',');
        size_t tlen = comma ? (size_t)(comma - p) : strlen(p);
        if (tlen == nlen && !memcmp(p, name, nlen)) return 1;
        p = comma ? comma + 1 : p + tlen;
    }
    return 0;
}

// A snapshot of the entries of directory `node`, as getdents64 records in a temporary file whose
// offsets are the records' positions in it: the sandbox keeps the worker from listing a directory.
static int list_entries(const Rootfs *fs, RootfsNode node, int *file) {
    const char *allow = getenv("ELFRUN_LAUNCHD_ALLOW");
    int filter_daemons = 0;
    if (allow && *allow && node.fd >= 0) {
        char inside[ROOTFS_PATH_MAX];
        if (!dir_fs_ops.describe(mount_fs(fs, node), fs_node(fs, node), inside, sizeof(inside))) {
            size_t len = strlen(inside);
            const char suffix[] = "LaunchDaemons";
            size_t slen = sizeof(suffix) - 1;
            if (len >= slen && !strcmp(inside + len - slen, suffix)) filter_daemons = 1;
        }
    }
    KernelOpened opened;
    int error = dir_fs_ops.open(mount_fs(fs, node), fs_node(fs, node), "", KOPEN_RDONLY | KOPEN_DIRECTORY, 0, NULL, &opened);
    if (error) return error;
    FILE *output = tmpfile();
    if (!output) error = failure();
    unsigned char records[16384];
    uint64_t position = 0;
    while (!error) {
        int64_t size = opened.resource.ops->getdents(opened.resource.metadata, records, sizeof(records));
        if (size <= 0) {
            error = (int)size;
            break;
        }
        for (int64_t at = 0; at < size;) {
            uint16_t length;
            memcpy(&length, records + at + 16, sizeof(length));
            const char *name = (const char *)(records + at + 19);
            if (!filter_daemons || allow_list_contains(allow, name)) {
                position += length;
                memcpy(records + at + 8, &position, sizeof(position));
                if (fwrite(records + at, 1, length, output) != length) {
                    error = -LINUX_EIO;
                    break;
                }
            }
            at += length;
        }
    }
    if (!error && (fflush(output) || (*file = fcntl(fileno(output), F_DUPFD_CLOEXEC, 0)) < 0)) error = failure();
    if (!error && lseek(*file, 0, SEEK_SET) < 0) {
        error = failure();
        close(*file);
    }
    if (output) fclose(output);
    guest_resource_close(opened.resource);
    return error;
}

static int answer(const Rootfs *fs, const RootfsRequest *request, RootfsReply *reply, int *file) {
    RootfsNode node = request->nodes[0];
    void *dir = mount_fs(fs, node);
    KernelFsNode at = fs_node(fs, node);
    const char *path = request->paths[0];
    int nonzero = request->flags != 0;
    switch (request->query) {
    case ROOTFS_OPEN:
    case ROOTFS_OPEN_WHOLE: return open_entry(fs, request, reply, file);
    case ROOTFS_MEASURE_PLATFORM_CODE: case ROOTFS_VERIFY_PLATFORM_TEXT: {
        if (node.fd < 0) return -LINUX_EBADF;
        if (node.mount != ROOT_MOUNT || fs->mounts[ROOT_MOUNT].writable || !sealed_code_source(node.fd))
            return -LINUX_EACCES;
        int verified = request->query == ROOTFS_MEASURE_PLATFORM_CODE
            ? verify_open_code(fs, node.fd, APPLE_PLATFORM_REQUIREMENT, MAXIMUM_BOOT_CODE, reply->code_digest)
            : verify_library_text(fs, node.fd, request->flags, request->mode);
        return verified ? 0 : -LINUX_EACCES;
    }
    case ROOTFS_GETXATTR_FD: {
        if (node.fd < 0) return -LINUX_EBADF;
        if (!*path || strlen(path) > XATTR_MAXNAMELEN || request->flags > 65536) return -LINUX_EINVAL;
        if (!strncmp(path, "user.vmia.", sizeof("user.vmia.") - 1)) return -LINUX_ENODATA;
        size_t capacity = (size_t)request->flags;
        void *buffer = capacity ? malloc(capacity) : NULL;
        if (capacity && !buffer) return -LINUX_ENOMEM;
        ssize_t size = fgetxattr(node.fd, path, buffer, capacity, 0, 0);
        int error = size < 0 ? failure() : 0;
        if (!error && capacity && (size_t)size > capacity) error = -LINUX_ERANGE;
        if (!error && capacity && size > 0) {
            FILE *output = tmpfile();
            if (!output) error = failure();
            else {
                if (fwrite(buffer, 1, (size_t)size, output) != (size_t)size) error = -LINUX_EIO;
                else if (fflush(output) || (*file = fcntl(fileno(output), F_DUPFD_CLOEXEC, 0)) < 0)
                    error = failure();
                fclose(output);
            }
        }
        free(buffer);
        if (!error) reply->xattr_size = (uint64_t)size;
        return error;
    }
    case ROOTFS_STAT: {
        if (path && !strcmp(path, "launchd.plist")) {
            const char *override = getenv("ELFRUN_LAUNCHD_PLIST");
            if (override && *override) {
                int err = dir_fs_ops.stat(mount_fs(fs, (RootfsNode){-1, ROOT_MOUNT}),
                                          (KernelFsNode){.handle = (uintptr_t)(intptr_t)-1},
                                          override, nonzero, &reply->stat);
                if (!err) {
                    reply->stat.uid = 0;
                    reply->stat.gid = 0;
                }
                return err;
            }
        }
        int error = dir_fs_ops.stat(dir, at, path, nonzero, &reply->stat);
        if (!error && S_ISDIR(reply->stat.mode))
            error = dir_flags_at(fs, node, path, nonzero, &reply->stat.file_flags);
        return error;
    }
    case ROOTFS_STAT_WHOLE: {
        KernelFsLink link;
        int result = !dir_fs_ops.stat_whole ? KERNEL_FS_WALK
                                            : dir_fs_ops.stat_whole(dir, at, path, nonzero, &reply->stat, &link);
        if (!result && S_ISDIR(reply->stat.mode))
            result = dir_flags_at(fs, node, path, nonzero, &reply->stat.file_flags);
        return whole_reply(result, &link, reply);
    }
    case ROOTFS_LOOKUP: {
        if (!*path || strchr(path, '/') || !strcmp(path, ".") || !strcmp(path, "..")) return -LINUX_EINVAL;
        if (!strcmp(path, "launchd.plist")) {
            const char *override = getenv("ELFRUN_LAUNCHD_PLIST");
            if (override && *override) {
                int err = dir_fs_ops.stat(mount_fs(fs, (RootfsNode){-1, ROOT_MOUNT}),
                                          (KernelFsNode){.handle = (uintptr_t)(intptr_t)-1},
                                          override, 0, &reply->stat);
                if (!err) {
                    reply->stat.uid = 0;
                    reply->stat.gid = 0;
                }
                return err;
            }
        }
        KernelFsNode child = {0};
        int error = dir_fs_ops.lookup(dir, at, path, &reply->stat, nonzero ? &child : NULL);
        if (!error && S_ISDIR(reply->stat.mode)) {
            if (nonzero) {
                int fd = (int)child.handle;
                if (node.mount == ROOT_UPPER_MOUNT) error = read_dir_flags(fd, &reply->stat.file_flags);
                if (error) close(fd);
                else *file = fd;
            } else {
                error = dir_flags_at(fs, node, path, 1, &reply->stat.file_flags);
            }
        }
        return error;
    }
    case ROOTFS_STATFS: return dir_fs_ops.statfs(dir, at, path, &reply->statfs);
    case ROOTFS_ROOT_DEVICE_STATUS:
        if (node.mount != ROOT_MOUNT || node.fd >= 0 || *path || nonzero) return -LINUX_EINVAL;
        return ffsctl((int)at.handle, DARWIN_FSCTL_ROOT_DEVICE_STATUS,
                      &reply->root_device_status, 0) < 0 ? failure() : 0;
    case ROOTFS_READLINK: {
        int64_t length = dir_fs_ops.readlink(dir, at, path, reply->path, sizeof(reply->path) - 1);
        if (length < 0) return (int)length;
        reply->path[length] = 0;
        return 0;
    }
    case ROOTFS_DESCRIBE: return dir_fs_ops.describe(dir, at, reply->path, sizeof(reply->path));
    case ROOTFS_RECORD_READ:
    case ROOTFS_RECORD_FD: {
        int has = request->query == ROOTFS_RECORD_FD
                      ? (node.fd < 0 ? -LINUX_EBADF : host_owner_read_at(node.fd, ".", &reply->record.owner))
                      : dir_fs_hostfs.read_record(dir, at, path, &reply->record.owner);
        if (has < 0) return has;
        reply->record.has = has;
        return 0;
    }
    case ROOTFS_LIST: return list_entries(fs, node, file);
    default: break;
    }
    // The rest change the mount.
    if (!fs->mounts[node.mount].writable) return -LINUX_EROFS;
    switch (request->query) {
    case ROOTFS_MKDIR: return dir_fs_ops.mkdir(dir, at, path, request->mode, NULL);
    case ROOTFS_MKNOD: return dir_fs_ops.mknod(dir, at, path, request->mode, 0, NULL);
    case ROOTFS_SET_DIR_ATTRIBUTE: return write_dir_attribute(fs, node, request);
    case ROOTFS_UNLINK: {
        int error = nonzero ? allow_remove_dir(fs, node, path) : 0;
        return error ? error : dir_fs_ops.unlink(dir, at, path, nonzero);
    }
    case ROOTFS_RENAME:
    case ROOTFS_LINK: {
        RootfsNode to = request->nodes[1];
        if (to.mount != node.mount) return -LINUX_EXDEV;
        if (request->query == ROOTFS_LINK)
            return dir_fs_ops.link(dir, at, path, fs_node(fs, to), request->paths[1], nonzero);
        // All workers share this broker. Check here again in case a directory was marked
        // after a worker resolved its rename.
        int error = allow_remove_dir(fs, node, path);
        if (!error && !(request->flags & KERNEL_RENAME_NOREPLACE))
            error = allow_remove_dir(fs, to, request->paths[1]);
        return error ? error : dir_fs_ops.rename(dir, at, path, fs_node(fs, to), request->paths[1],
                                                 (unsigned)request->flags);
    }
    case ROOTFS_SYMLINK: return dir_fs_ops.symlink(dir, request->paths[1], at, path, NULL);
    case ROOTFS_CHMOD: return dir_fs_ops.chmod(dir, at, path, request->mode, nonzero);
    case ROOTFS_CHOWN:
        return dir_fs_ops.chown(dir, at, path, request->owner.uid, request->owner.gid, request->mode, nonzero);
    case ROOTFS_RECORD_WRITE: return dir_fs_hostfs.write_record(dir, at, path, nonzero ? NULL : &request->owner);
    case ROOTFS_CREATE: {
        int directory = (request->mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR;
        KernelOpened opened = {0};
        int result = dir_fs_hostfs.create(dir, at, path, request->mode, request->flags | KOPEN_NONBLOCK, &request->owner,
                                          directory ? NULL : &opened, request->stage);
        if (result == KERNEL_HOSTFS_STAGES) {
            reply->outcome = result;
            return 0;
        }
        if (result || directory) return result;
        int fd = host_file_fd(&opened.resource);
        if ((*file = fcntl(fd, F_DUPFD_CLOEXEC, 0)) < 0) result = failure();
        guest_resource_close(opened.resource);
        return result;
    }
    case ROOTFS_TIMES: return dir_fs_ops.utimens(dir, at, path, request->times, nonzero);
    case ROOTFS_CHMOD_FD:
        if (node.fd < 0) return -LINUX_EBADF;
        if (fchmod(node.fd, (mode_t)(request->mode & 07777))) return failure();
        host_owner_chmod_at(node.fd, ".", 0, request->mode);
        return 0;
    case ROOTFS_CHOWN_FD:
        if (node.fd < 0) return -LINUX_EBADF;
        return host_owner_chown_at(node.fd, ".", 0, request->uid, request->gid, request->mode);
    case ROOTFS_TIMES_FD: {
        if (node.fd < 0) return -LINUX_EBADF;
        struct timespec times[2];
        host_times_from_kernel(request->times, times);
        return futimens(node.fd, times) ? failure() : 0;
    }
    default: return -LINUX_EINVAL;
    }
}

int rootfs_answer(const Rootfs *fs, const RootfsRequest *request, RootfsReply *reply, int *file) {
    // A DirFs creates with the modes it is given: the worker's core/ applied the guest's umask.
    mode_t mask = umask(0);
    int error = answer(fs, request, reply, file);
    umask(mask);
    return error;
}

int rootfs_socket_key(const Rootfs *fs, RootfsNode node, const char *path, char key[ROOTFS_PATH_MAX]) {
    const char *slash = strrchr(path, '/');
    const char *name = slash ? slash + 1 : path;
    if (!*name || !strcmp(name, ".") || !strcmp(name, "..")) return EINVAL;
    char parent[ROOTFS_PATH_MAX];
    size_t length = slash ? (size_t)(slash - path) : 0;
    memcpy(parent, path, length);
    parent[length] = 0;
    KernelOpened opened;
    const RootfsMount *mount = &fs->mounts[node.mount];
    int error = dir_fs_ops.open(mount_fs(fs, node), fs_node(fs, node), parent, KOPEN_RDONLY | KOPEN_DIRECTORY, 0,
                                NULL, &opened);
    if (error) return rootfs_host_error(error);
    char inside[ROOTFS_PATH_MAX];
    error = dir_fs_ops.describe_file((void *)&mount->dir, &opened.resource, inside, sizeof(inside));
    guest_resource_close(opened.resource);
    if (error) return rootfs_host_error(error);
    const char *head = strcmp(mount->prefix, "/") ? mount->prefix : "";
    const char *middle = strcmp(inside, "/") ? inside : "";
    int size = snprintf(key, ROOTFS_PATH_MAX, "%s%s/%s", head, middle, name);
    return size < 0 || size >= ROOTFS_PATH_MAX ? ENAMETOOLONG : 0;
}

int rootfs_exists(const Rootfs *fs, RootfsNode node, const char *path) {
    KernelStat status;
    int error = dir_fs_ops.stat(mount_fs(fs, node), fs_node(fs, node), path, 1, &status);
    return error ? rootfs_host_error(error) : 0;
}
