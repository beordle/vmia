// The launcher's side of the guest's host directories (rootfs.h).

#include "rootfs.h"
#include "core/fs/overlayfs.h"
#include "core/fs/listing.h"
#include "abi/darwin/codesign.h"
#include "abi/darwin/macho.h"
#include "abi/darwin/sandbox.h"
#include "abi/darwin/wire.h"
#include "host/posix/errno_map.h"
#include "../posix/host_file.h"

#include <errno.h>
#include <fcntl.h>
#include <removefile.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mman.h>
#include "core/fd/owner.h"
#include "personality/darwin/program.h"
#include <sys/mount.h>
#include <sys/stat.h>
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

enum { MAXIMUM_BOOT_CODE = 256 * 1024 * 1024, CODE_CACHE_SLOTS = 256 };
static const DarwinCodesignPolicy APPLE_PLATFORM_POLICY = {
    .require_apple_anchor = 1,
    .require_platform = 1,
};

typedef struct {
    int occupied;
    int valid;
    dev_t dev;
    ino_t ino;
    off_t size;
    uint8_t digest[SHA256_DIGEST_BYTES];
} CodeVerifyCacheEntry;

static CodeVerifyCacheEntry code_verify_cache[CODE_CACHE_SLOTS];
static size_t code_verify_cache_next = 0;
static pthread_mutex_t code_verify_cache_lock = PTHREAD_MUTEX_INITIALIZER;

static int sealed_code_source(int fd);

static int verify_open_code(const Rootfs *fs, int source, const DarwinCodesignPolicy *policy,
                            size_t maximum, uint8_t *digest) {
    (void)fs;
    struct stat status;
    if (fstat(source, &status) || !S_ISREG(status.st_mode) || status.st_size <= 0 ||
        (uint64_t)status.st_size > maximum)
        return 0;
    const size_t size = (size_t)status.st_size;
    const int cacheable = (policy == &APPLE_PLATFORM_POLICY) && sealed_code_source(source);
    if (cacheable) {
        pthread_mutex_lock(&code_verify_cache_lock);
        for (size_t i = 0; i < CODE_CACHE_SLOTS; ++i) {
            const CodeVerifyCacheEntry *e = &code_verify_cache[i];
            if (e->occupied && e->dev == status.st_dev && e->ino == status.st_ino && e->size == status.st_size) {
                int cached_valid = e->valid;
                if (cached_valid && digest) memcpy(digest, e->digest, SHA256_DIGEST_BYTES);
                pthread_mutex_unlock(&code_verify_cache_lock);
                return cached_valid;
            }
        }
        pthread_mutex_unlock(&code_verify_cache_lock);
    }

    // For sealed read-only APFS volumes the bytes are immutable, so mmap is zero-copy and race-free.
    // Otherwise read into a private buffer so signature verification and measurement hash the same bytes.
    const uint8_t *bytes = NULL;
    void *mapped = MAP_FAILED;
    uint8_t *copied = NULL;
    if (sealed_code_source(source)) {
        mapped = mmap(NULL, size, PROT_READ, MAP_PRIVATE, source, 0);
        if (mapped == MAP_FAILED) return 0;
        bytes = (const uint8_t *)mapped;
    } else {
        copied = malloc(size);
        if (!copied) return 0;
        size_t at = 0;
        while (at < size) {
            ssize_t n = pread(source, copied + at, size - at, (off_t)at);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { free(copied); return 0; }
            at += (size_t)n;
        }
        bytes = copied;
    }

    int valid = darwin_codesign_verify(bytes, size, policy, NULL, NULL, NULL);
    uint8_t computed[SHA256_DIGEST_BYTES];
    if (valid && (digest || cacheable)) {
        Sha256 hash;
        sha256_init(&hash);
        sha256_update(&hash, bytes, size);
        sha256_final(&hash, computed);
        if (digest) memcpy(digest, computed, SHA256_DIGEST_BYTES);
    }

    if (mapped != MAP_FAILED) munmap(mapped, size);
    free(copied);

    if (cacheable) {
        pthread_mutex_lock(&code_verify_cache_lock);
        CodeVerifyCacheEntry *slot = &code_verify_cache[code_verify_cache_next++ % CODE_CACHE_SLOTS];
        slot->occupied = 1;
        slot->valid = valid;
        slot->dev = status.st_dev;
        slot->ino = status.st_ino;
        slot->size = status.st_size;
        if (valid) memcpy(slot->digest, computed, SHA256_DIGEST_BYTES);
        pthread_mutex_unlock(&code_verify_cache_lock);
    }
    return valid;
}

static int verify_boot_executable(Rootfs *fs, const char *path, const DarwinCodesignPolicy *policy,
                                  uint8_t digest[SHA256_DIGEST_BYTES]) {
    DirFs *lower = &fs->mounts[ROOT_MOUNT].dir;
    KernelOpened opened;
    if (dir_fs_ops.open(lower, dir_fs_root(lower), path, KOPEN_NOFOLLOW | KOPEN_NONBLOCK, 0, NULL, &opened)) return 0;
    int valid = verify_open_code(fs, host_file_fd(&opened.resource), policy, MAXIMUM_BOOT_CODE, digest);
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
    return text && verify_open_code(fs, fd, &APPLE_PLATFORM_POLICY, size, NULL);
}

static int prepare_darwin_boot_code(Rootfs *fs) {
    static const DarwinCodesignPolicy dirhelper_policy = {
        .require_apple_anchor = 1,
        .require_identifier = "com.apple.dirhelper",
        .require_entitlement = "com.apple.rootless.storage.folders",
    };
    static const DarwinCodesignPolicy dyld_policy = {
        .require_apple_anchor = 1,
    };
    DarwinBootCode code = {0};
    if (!verify_boot_executable(fs, "usr/libexec/dirhelper", &dirhelper_policy, code.dirhelper) ||
        !verify_boot_executable(fs, "usr/lib/dyld", &dyld_policy, code.dyld)) return 0;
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
        (void)mkdirat(upper, "Users", 0755);
        const char *u501_dirs[] = {
            "Users/vmia", "Users/vmia/Desktop", "Users/vmia/Documents", "Users/vmia/Downloads",
            "Users/vmia/Movies", "Users/vmia/Music", "Users/vmia/Pictures", "Users/vmia/Public",
            "Users/vmia/Library", "Users/vmia/Library/Preferences", "Users/vmia/Library/Caches",
            "Users/vmia/Library/Application Support",
        };
        const uint32_t u501_owner[4] = {1u, 501u, 20u, 0u};
        for (size_t i = 0; i < sizeof(u501_dirs) / sizeof(u501_dirs[0]); ++i) {
            (void)mkdirat(upper, u501_dirs[i], 0755);
            int dfd = openat(upper, u501_dirs[i], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (dfd >= 0) {
                (void)fsetxattr(dfd, "user.vmia.owner", u501_owner, sizeof(u501_owner), 0, 0);
                close(dfd);
            }
        }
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
    if (mkdirat(upper, path, mode)) {
        if (errno != EEXIST) return -1;
        return 0;
    }
    (void)fchmodat(upper, path, mode, 0);
    return 0;
}

static void inherit_lower_owner(DirFs *lower_dir, int upper, const char *path, mode_t mode) {
    KernelStat st;
    if (!dir_fs_ops.stat(lower_dir, dir_fs_root(lower_dir), path, 1, &st) && (st.uid || st.gid))
        (void)host_owner_chown_at(upper, path, 1, st.uid, st.gid, (uint32_t)(mode & 07777));
}

static int ensure_upper_marker(int upper, const char *path) {
    int fd = openat(upper, path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    return fd < 0 || close(fd) ? -1 : 0;
}

static int seed_opaque_if_inaccessible(DirFs *lower_dir, int upper, const char *const *parents, size_t nparents,
                                       const char *target) {
    char marker_path[ROOTFS_PATH_MAX];
    snprintf(marker_path, sizeof(marker_path), "%s/.wh..wh..opq", target);
    if (faccessat(upper, marker_path, F_OK, 0) == 0) return 0;
    KernelOpened opened;
    int err = dir_fs_ops.open(lower_dir, dir_fs_root(lower_dir), target, KOPEN_DIRECTORY | KOPEN_NOFOLLOW, 0,
                              NULL, &opened);
    if (!err) {
        // macOS DataVault directories (e.g. drwx---r-x root:wheel) allow open(O_DIRECTORY)
        // on the unprivileged host, then fail getdirentries64 with EPERM. Probe getdents too.
        unsigned char probe[4096];
        int64_t listed = opened.resource.ops && opened.resource.ops->getdents
            ? opened.resource.ops->getdents(opened.resource.metadata, probe, sizeof(probe))
            : 0;
        guest_resource_close(opened.resource);
        if (listed >= 0) return 0;
        err = (int)listed;
    }
    if (err != -LINUX_EACCES && err != -LINUX_EPERM) return 0;
    for (size_t i = 0; i < nparents; ++i)
        if (ensure_upper_dir(upper, parents[i], 0755)) return -1;
    if (ensure_upper_dir(upper, target, 0755)) return -1;
    inherit_lower_owner(lower_dir, upper, target, 0755);
    return ensure_upper_marker(upper, marker_path);
}

static int seed_opaque_inaccessible_children(DirFs *lower_dir, int upper, const char *const *parents, size_t nparents,
                                             const char *dir_path) {
    KernelOpened dir;
    if (dir_fs_ops.open(lower_dir, dir_fs_root(lower_dir), dir_path, KOPEN_DIRECTORY | KOPEN_NOFOLLOW, 0, NULL, &dir))
        return 0;
    int result = 0;
    unsigned char entries[4096];
    while (!result && dir.resource.ops && dir.resource.ops->getdents) {
        int64_t n = dir.resource.ops->getdents(dir.resource.metadata, entries, sizeof(entries));
        if (n <= 0) break;
        for (size_t at = 0; at < (size_t)n;) {
            enum { LINUX_NAME = 19 };
            if ((size_t)n - at <= LINUX_NAME) break;
            uint16_t reclen;
            memcpy(&reclen, entries + at + 16, sizeof(reclen));
            if (reclen <= LINUX_NAME || reclen > (size_t)n - at) break;
            uint8_t dtype = entries[at + 18];
            const char *name = (const char *)entries + at + LINUX_NAME;
            at += reclen;
            if (dtype != KERNEL_DT_DIR && dtype != 0) continue;
            if (!strcmp(name, ".") || !strcmp(name, "..") || !strcmp(name, "dslocal") ||
                !strcmp(name, "timezone") || !strcmp(name, "dyld") || !strcmp(name, "oah") ||
                !strcmp(name, "mds") || !strcmp(name, "diagnostics") || !strcmp(name, "uuidtext"))
                continue;
            char target[ROOTFS_PATH_MAX];
            int len = snprintf(target, sizeof(target), "%s/%s", dir_path, name);
            if (len <= 0 || (size_t)len >= sizeof(target)) continue;
            if (seed_opaque_if_inaccessible(lower_dir, upper, parents, nparents, target)) {
                result = -1;
                break;
            }
        }
    }
    guest_resource_close(dir.resource);
    return result;
}

static int lower_exists(DirFs *lower, const char *path) {
    KernelStat status;
    int error = dir_fs_ops.stat(lower, dir_fs_root(lower), path, 1, &status);
    return error ? rootfs_host_error(error) : 0;
}

static int prepare_darwin_upper(Rootfs *fs, int upper) {
    DirFs *lower_dir = &fs->mounts[ROOT_MOUNT].dir;
    const char cache[] = "System/Library/dyld";
    const char cryptex[] = "/System/Cryptexes/OS/System/Library/dyld";
    if (lower_exists(lower_dir, cache) == ENOENT && !lower_exists(lower_dir, cryptex + 1)) {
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
    // Provide opendirectoryd's root temp directory so it does not need dirhelper during bootstrap.
    if (ensure_upper_dir(upper, "private/var/folders/zz", 0755) ||
        ensure_upper_dir(upper, "private/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000", 0755) ||
        ensure_upper_dir(upper, "private/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000/T", 0700) ||
        ensure_upper_dir(upper, "private/var/folders/zz/zyxvpxvq6csfxvn_n0000000000000/T/com.apple.opendirectoryd", 0700))
        return -1;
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
    if (faccessat(upper, "private/var/db/dslocal/nodes/Default/.wh..wh..opq", F_OK, 0) != 0) {
        KernelOpened dslocal;
        int dslocal_err = dir_fs_ops.open(lower_dir, dir_fs_root(lower_dir),
                                          "private/var/db/dslocal/nodes/Default", KOPEN_DIRECTORY | KOPEN_NOFOLLOW, 0,
                                          NULL, &dslocal);
        if (!dslocal_err) guest_resource_close(dslocal.resource);
        else if (dslocal_err == -LINUX_EACCES && seed_darwin_dslocal(lower_dir, upper)) return -1;
    }
    // Seed LocalKDC config record in dslocal so Heimdal kdc and digest-service find /Config/KerberosKDC.
    if (faccessat(upper, "private/var/db/dslocal/nodes/Default/config", F_OK, 0) == 0 &&
        faccessat(upper, "private/var/db/dslocal/nodes/Default/config/KerberosKDC.plist", F_OK, 0) != 0) {
        static const char kdc_plist[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\">\n<dict>\n"
            "  <key>generateduid</key><array><string>FFFFEEEE-DDDD-CCCC-BBBB-AAAA00004B44</string></array>\n"
            "  <key>name</key><array><string>KerberosKDC</string></array>\n"
            "  <key>realname</key><array><string>LKDC:SHA1.0123456789ABCDEF0123456789ABCDEF01234567</string></array>\n"
            "</dict>\n</plist>\n";
        (void)write_upper_file(upper, "private/var/db/dslocal/nodes/Default/config/KerberosKDC.plist", kdc_plist);
    }
    // Isolate host-restricted system daemon state directories into opaque upper directories
    // so guest daemons (tccd, apsd, securityagent, cryptexd, modelmanagerd, searchpartyd, etc.)
    // can manage their own databases cleanly without hitting host DataVault/owner EPERM/EACCES.
    const char *tcc_parents[] = {"Library", "Library/Application Support"};
    if (seed_opaque_if_inaccessible(lower_dir, upper, tcc_parents, 2, "Library/Application Support/com.apple.TCC") ||
        seed_opaque_if_inaccessible(lower_dir, upper, tcc_parents, 2, "Library/Application Support/ApplePushService"))
        return -1;
    const char *db_parents[] = {"private", "private/var", "private/var/db"};
    if (seed_opaque_inaccessible_children(lower_dir, upper, db_parents, 3, "private/var/db"))
        return -1;
    const char *preboot_parents[] = {"System", "System/Volumes", "System/Volumes/Preboot"};
    if (seed_opaque_if_inaccessible(lower_dir, upper, preboot_parents, 3,
                                    "System/Volumes/Preboot/com.apple.security.cryptexd"))
        return -1;
    // Isolate /private/var/db/mds/system so guest securityd creates its own clean MDS lock/db
    // instead of colliding with live host .fl* lockfiles on the lower layer.
    if (ensure_upper_dir(upper, "private/var/db/mds", 0755) ||
        ensure_upper_dir(upper, "private/var/db/mds/system", 0755) ||
        ensure_upper_marker(upper, "private/var/db/mds/system/.wh..wh..opq"))
        return -1;
    // Pre-create ConfigurationProfiles/{Settings,Store} so ManagedClient and mdmclient don't
    // spin-retry open(.createStore.lock, O_CREAT|O_EXCL) for 4s per process on ENOENT.
    if (ensure_upper_dir(upper, "private/var/db/ConfigurationProfiles", 0755) ||
        ensure_upper_dir(upper, "private/var/db/ConfigurationProfiles/Settings", 0755) ||
        ensure_upper_dir(upper, "private/var/db/ConfigurationProfiles/Store", 0755))
        return -1;
    // Isolate /private/var/protected/{trustd,sfanalytics} so guest trustd (uid 282) creates its own
    // SQLite caches instead of blocking on host live trustd's WAL locks or SIP-protected private/.
    if (ensure_upper_dir(upper, "private/var/protected", 0755) ||
        ensure_upper_dir(upper, "private/var/protected/trustd", 0755) ||
        ensure_upper_dir(upper, "private/var/protected/trustd/private", 0777) ||
        ensure_upper_dir(upper, "private/var/protected/trustd/SupplementalsAssets", 0777) ||
        ensure_upper_dir(upper, "private/var/protected/sfanalytics", 0777) ||
        ensure_upper_marker(upper, "private/var/protected/trustd/.wh..wh..opq") ||
        ensure_upper_marker(upper, "private/var/protected/sfanalytics/.wh..wh..opq"))
        return -1;
    inherit_lower_owner(lower_dir, upper, "private/var/protected/trustd", 0755);
    inherit_lower_owner(lower_dir, upper, "private/var/protected/trustd/private", 0777);
    inherit_lower_owner(lower_dir, upper, "private/var/protected/trustd/SupplementalsAssets", 0777);
    inherit_lower_owner(lower_dir, upper, "private/var/protected/sfanalytics", 0777);
    // Isolate host /private/var/db/{diagnostics,uuidtext} so guest logd does not scan thousands of
    // live host log archives on every boot.
    if (ensure_upper_dir(upper, "private/var/db/diagnostics", 0755) ||
        ensure_upper_dir(upper, "private/var/db/uuidtext", 0755) ||
        ensure_upper_marker(upper, "private/var/db/diagnostics/.wh..wh..opq") ||
        ensure_upper_marker(upper, "private/var/db/uuidtext/.wh..wh..opq"))
        return -1;
    // Isolate host physical /System/Volumes/Hardware/MobileActivation so guest mobileactivationd
    // does not attempt to validate the host Mac's physical SEP UCRT against virtualized hardware.
    if (ensure_upper_dir(upper, "System", 0755) ||
        ensure_upper_dir(upper, "System/Volumes", 0755) ||
        ensure_upper_dir(upper, "System/Volumes/Hardware", 0755) ||
        ensure_upper_dir(upper, "System/Volumes/Hardware/MobileActivation", 0755) ||
        ensure_upper_marker(upper, "System/Volumes/Hardware/MobileActivation/.wh..wh..opq"))
        return -1;
    return 0;
}

static unsigned mount_flags(const RunMount *mount) {
    unsigned flags = mount->immutable ? ROOTFS_IMMUTABLE : (mount->read_only ? 0 : ROOTFS_WRITABLE);
    if (mount->cache == RUN_CACHE_TRUST) flags |= ROOTFS_CACHE_TRUST;
    else if (mount->cache == RUN_CACHE_NONE) flags |= ROOTFS_CACHE_NONE;
    return flags;
}

static int add_source(RootfsConfig *config, const char *host, const char *guest, unsigned flags, char *message,
                      size_t capacity) {
    if (config->count == sizeof(config->mounts) / sizeof(config->mounts[0])) {
        snprintf(message, capacity, "a Darwin instance takes at most %zu host directories",
                 sizeof(config->mounts) / sizeof(config->mounts[0]));
        return EINVAL;
    }
    if (guest[0] != '/' || strlen(guest) >= ROOTFS_PREFIX_MAX) {
        snprintf(message, capacity, "%.200s: the guest path is not absolute, or longer than %d bytes", guest,
                 ROOTFS_PREFIX_MAX - 1);
        return EINVAL;
    }
    config->mounts[config->count++] = (__typeof__(config->mounts[0])){host, guest, flags};
    return 0;
}

int rootfs_config_from_spec(const RunSpec *spec, RootfsConfig *config, char *message, size_t capacity) {
    int empty = run_spec_empty_root(spec);
    if (!empty && ((spec->root_kind != RUN_ROOT_DIRECTORY && spec->root_kind != RUN_ROOT_PACK) || !spec->root.host)) {
        snprintf(message, capacity, "a Darwin instance's root is a host directory, rootfs pack, or empty (--root)");
        return EINVAL;
    }
    *config = (RootfsConfig){0};
    int error;
    if (empty) {
        error = add_source(config, "", "/", ROOTFS_EMPTY, message, capacity);
    } else {
        unsigned root_flags = mount_flags(&spec->root);
        if (spec->root_kind == RUN_ROOT_PACK) {
            root_flags |= ROOTFS_PACK;
            if (!strncmp(spec->root.host, "http://", 7) || !strncmp(spec->root.host, "https://", 8))
                root_flags |= ROOTFS_PACK_URL;
        }
        error = add_source(config, spec->root.host, "/", root_flags, message, capacity);
    }
    if (!error && spec->upper)
        error = add_source(config, spec->upper, "/", ROOTFS_WRITABLE | ROOTFS_UPPER, message, capacity);
    for (size_t i = 0; !error && i < spec->mount_count; ++i)
        error = add_source(config, spec->mounts[i].host, spec->mounts[i].guest, mount_flags(&spec->mounts[i]),
                           message, capacity);
    return error;
}

static int add_mount(Rootfs *fs, const char *host, const char *guest, unsigned flags, int pinned) {
    // The user selects the directories, which may themselves be host symbolic links.
    RootfsMount *mount = &fs->mounts[fs->count];
    *mount = (RootfsMount){.flags = flags, .pack_fd = -1};
    strcpy(mount->prefix, guest);
    if (flags & ROOTFS_EMPTY) {
        ++fs->count;
        return 0;
    }
    if (flags & ROOTFS_PACK) {
        if (flags & ROOTFS_PACK_URL) {
            ++fs->count;
            return 0;
        }
        int fd = flags & ROOTFS_PINNED ? fcntl(pinned, F_DUPFD_CLOEXEC, 3) : open(host, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return errno;
        struct stat st;
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0) {
            int err = fd >= 0 && !fstat(fd, &st) ? EINVAL : errno;
            close(fd);
            return err;
        }
        mount->pack_fd = fd;
        ++fs->count;
        return 0;
    }
    int error = dir_fs_init(&mount->dir, host, NULL);
    if (error) return rootfs_host_error(error);
    ++fs->count;
    return 0;
}

int rootfs_init(Rootfs *fs, const RootfsConfig *config, const char *scratch_directory) {
    *fs = (Rootfs){0};
    if (!config->count || config->count >= ROOTFS_MOUNT_MAX || strcmp(config->mounts[0].guest, "/") ||
        (config->mounts[0].flags & ROOTFS_UPPER)) {
        errno = EINVAL;
        return -1;
    }
    int boot_darwin = config->boot_darwin;
    int has_config_upper = config->count >= 2 && (config->mounts[1].flags & ROOTFS_UPPER);
    const char *upper_host = has_config_upper ? config->mounts[1].host : NULL;
    char guest_tmp[sizeof(fs->scratch) + sizeof("/tmp")];
    char guest_var_run[sizeof(fs->scratch) + sizeof("/var_run")];
    char guest_upper[sizeof(fs->scratch) + sizeof("/upper")];
    const char *auto_upper = NULL;
    const char *var_run_dir = NULL;
    if (boot_darwin) {
        strcpy(fs->scratch, "/private/tmp/elfrun-tmp.XXXXXX");
        if (!mkdtemp(fs->scratch)) {
            fs->scratch[0] = 0;
            return -1;
        }
        snprintf(guest_var_run, sizeof(guest_var_run), "%s/var_run", fs->scratch);
        if (mkdir(guest_var_run, 0755)) goto failed;
        var_run_dir = guest_var_run;
        // Without --upper, the boot writes in an upper directory of its own.
        if (!has_config_upper) {
            if (!scratch_directory || !*scratch_directory) {
                snprintf(guest_tmp, sizeof(guest_tmp), "%s/tmp", fs->scratch);
                if (mkdir(guest_tmp, 0700) || chmod(guest_tmp, 01777)) goto failed;
                scratch_directory = guest_tmp;
            }
            snprintf(guest_upper, sizeof(guest_upper), "%s/upper", fs->scratch);
            if (mkdir(guest_upper, 0755)) goto failed;
            auto_upper = guest_upper;
            upper_host = auto_upper;
        }
    }
    // Mount an explicit scratch /tmp only when the caller asks for one on a host-directory root.
    // Otherwise core/fs/mount_plan.c matches Linux and Windows: pack/empty roots get builtin tmpfs
    // at /tmp, and host-directory roots use their own /tmp.
    int tmp = scratch_directory && *scratch_directory && !(config->mounts[0].flags & (ROOTFS_PACK | ROOTFS_EMPTY));
    for (unsigned i = 0; i < config->count; ++i) tmp &= strcmp(config->mounts[i].guest, "/tmp") != 0;
    int error = 0;
    for (unsigned i = 0; !error && i < config->count; ++i) {
        unsigned flags = config->mounts[i].flags;
        // An upper layer goes over the mount before it, at its place.
        if ((flags & ROOTFS_UPPER) && strcmp(config->mounts[i].guest, fs->mounts[fs->count - 1].prefix)) error = EINVAL;
        if (!error) error = add_mount(fs, config->mounts[i].host, config->mounts[i].guest, flags, config->pinned_pack);
        if (!error && i == 0 && auto_upper) {
            if (fs->count >= ROOTFS_MOUNT_MAX) error = EINVAL;
            else error = add_mount(fs, auto_upper, "/", ROOTFS_WRITABLE | ROOTFS_UPPER, -1);
        }
        // /tmp and per-boot ephemeral /private/var/run after the root and its upper layer.
        int root_done = i + 1 == config->count || !(config->mounts[i + 1].flags & ROOTFS_UPPER);
        if (!error && i <= 1 && tmp && root_done) {
            if (fs->count >= ROOTFS_MOUNT_MAX) error = EINVAL;
            else error = add_mount(fs, scratch_directory, "/tmp", ROOTFS_WRITABLE | ROOTFS_SCRATCH, -1);
            tmp = 0;
        }
        if (!error && i <= 1 && var_run_dir && root_done) {
            if (fs->count >= ROOTFS_MOUNT_MAX) error = EINVAL;
            else error = add_mount(fs, var_run_dir, "/private/var/run", ROOTFS_WRITABLE | ROOTFS_SCRATCH, -1);
            var_run_dir = NULL;
        }
    }
    if (error) {
        rootfs_destroy(fs);
        errno = error;
        return -1;
    }
    if (boot_darwin && upper_host) {
        int fd = open(upper_host, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) goto failed;
        int prep_error = prepare_darwin_upper(fs, fd) ? errno : 0;
        close(fd);
        if (prep_error) { errno = prep_error; goto failed; }
        int verified = prepare_darwin_boot_code(fs);
        if (getenv("ELFRUN_TRACE")) fprintf(stderr, "elfrun Darwin storage service code verification=%d\n", verified);
    }
    return 0;
failed: {
    int err = errno;
    rootfs_destroy(fs);
    errno = err;
    return -1;
}
}

int rootfs_boot_darwin(Rootfs *fs, const char *root) {
    RootfsConfig config = {
        .mounts = {{.host = root, .guest = "/", .flags = 0}},
        .count = 1,
        .boot_darwin = 1,
        .external_darwin_root = 1,
    };
    return rootfs_init(fs, &config, NULL);
}

unsigned rootfs_darwin_sandbox_schema(const Rootfs *fs) {
    if (!fs->count) return 0;
    const RootfsMount *root = &fs->mounts[ROOT_MOUNT];
    if (root->flags & (ROOTFS_WRITABLE | ROOTFS_PACK | ROOTFS_EMPTY)) return 0;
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
    for (unsigned mount = 0; mount < fs->count; ++mount) {
        if (fs->mounts[mount].flags & ROOTFS_EMPTY) {
            continue;
        } else if (fs->mounts[mount].flags & ROOTFS_PACK) {
            if (fs->mounts[mount].pack_fd >= 0) close(fs->mounts[mount].pack_fd);
            fs->mounts[mount].pack_fd = -1;
        } else {
            dir_fs_destroy(&fs->mounts[mount].dir);
        }
    }
    fs->count = 0;
    if (fs->scratch[0]) removefile(fs->scratch, NULL, REMOVEFILE_RECURSIVE);
    fs->scratch[0] = 0;
}

static void *mount_fs(const Rootfs *fs, RootfsNode node) { return (void *)&fs->mounts[node.mount].dir; }

static KernelFsNode fs_node(const Rootfs *fs, RootfsNode node) {
    return node.fd < 0 ? dir_fs_root(&fs->mounts[node.mount].dir) : (KernelFsNode){.handle = (uintptr_t)node.fd};
}

static int write_dir_attribute(const Rootfs *fs, RootfsNode node, const RootfsRequest *request) {
    if (!(fs->mounts[node.mount].flags & ROOTFS_UPPER)) return -LINUX_EOPNOTSUPP;
    if (request->flags > UINT32_MAX) return -LINUX_EINVAL;
    if (*request->paths[0]) {
        if (request->mode != KERNEL_DIR_FILE_FLAGS) return -LINUX_EOPNOTSUPP;
        return dir_fs_ops.set_file_flags(mount_fs(fs, node), fs_node(fs, node), request->paths[0],
                                         (uint32_t)request->flags, request->uid != 0);
    }
    if (node.fd < 0) return -LINUX_EINVAL;
    struct stat status;
    if (fstat(node.fd, &status)) return failure();
    if (!status.st_nlink) return -LINUX_ENOENT;
    if (request->mode == KERNEL_DIR_FILE_FLAGS) {
        if (!S_ISDIR(status.st_mode) && !S_ISREG(status.st_mode) && !S_ISLNK(status.st_mode))
            return -LINUX_ENOTDIR;
        int err = write_dir_flags(node.fd, (uint32_t)request->flags);
        if (!err) kernel_owner_forget(status.st_dev, status.st_ino);
        return err;
    }
    if (!S_ISDIR(status.st_mode)) return -LINUX_ENOTDIR;
    if (request->mode != KERNEL_DIR_STORAGE_LABEL ||
        (request->flags != KERNEL_STORAGE_LABEL_FOLDERS && request->flags != KERNEL_STORAGE_LABEL_DATAVAULT))
        return -LINUX_EOPNOTSUPP;
    if (!fs->boot_code.verified) return -LINUX_EPERM;
    const char *label = request->flags == KERNEL_STORAGE_LABEL_FOLDERS
                            ? "folders"
                            : (request->paths[1] && *request->paths[1] ? request->paths[1] : "datavault");
    if (request->flags == KERNEL_STORAGE_LABEL_FOLDERS && request->paths[1] && *request->paths[1] &&
        strcmp(request->paths[1], "folders"))
        return -LINUX_EINVAL;
    size_t label_len = strlen(label);
    if (!label_len || label_len >= KERNEL_STORAGE_LABEL_MAX || strchr(label, '/')) return -LINUX_EINVAL;
    char inside[ROOTFS_PATH_MAX];
    int error = dir_fs_ops.describe(mount_fs(fs, node), fs_node(fs, node), inside, sizeof(inside));
    if (error) return error;
    const char *directory = kernel_path_below(inside, "/private/var/folders");
    if (!directory || !*directory) return -LINUX_EPERM;
    return fsetxattr(node.fd, STORAGE_LABEL_ATTRIBUTE, label, label_len, 0, 0) ? failure() : 0;
}

static int dir_flags_at(const Rootfs *fs, RootfsNode node, const char *path, int nofollow, uint32_t *flags) {
    *flags = 0;
    if (!(fs->mounts[node.mount].flags & ROOTFS_UPPER)) return 0;
    KernelFsNode at = fs_node(fs, node);
    if (!*path) return read_dir_flags((int)at.handle, flags);
    if (!strchr(path, '/') && strcmp(path, ".") && strcmp(path, "..")) {
        int fd = openat((int)at.handle, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | (nofollow ? O_NOFOLLOW : 0));
        if (fd < 0) return failure();
        int error = read_dir_flags(fd, flags);
        close(fd);
        return error;
    }
    KernelOpened opened;
    unsigned open_flags = KOPEN_PATH | (nofollow ? KOPEN_NOFOLLOW : 0);
    int error = dir_fs_ops.open(mount_fs(fs, node), at, path, open_flags, 0, NULL, &opened);
    if (error) return error;
    error = read_dir_flags(host_file_fd(&opened.resource), flags);
    guest_resource_close(opened.resource);
    return error;
}

typedef struct {
    const Rootfs *fs;
    RootfsNode node;
    const char *path;
    int fd;
} RootfsDirFlagsCtx;

static int rootfs_read_dir_flags_fd_cb(void *context, uint32_t *out) {
    const RootfsDirFlagsCtx *c = context;
    return read_dir_flags(c->fd, out);
}

static int rootfs_read_dir_flags_at_cb(void *context, uint32_t *out) {
    const RootfsDirFlagsCtx *c = context;
    return dir_flags_at(c->fs, c->node, c->path, 1, out);
}

static int allow_remove_dir(const Rootfs *fs, RootfsNode node, const char *path) {
    uint32_t flags;
    int error = dir_flags_at(fs, node, path, 1, &flags);
    if (error == -LINUX_ENOENT || error == -LINUX_ELOOP || error == -LINUX_ENOTDIR) return 0;
    if (error) return error;
    return flags & KERNEL_FILE_NOUNLINK ? -LINUX_EPERM : 0;
}

int rootfs_check_node(const Rootfs *fs, RootfsNode node) {
    if (node.mount < 0 || (unsigned)node.mount >= fs->count) return -LINUX_EINVAL;
    if (fs->mounts[node.mount].flags & (ROOTFS_PACK | ROOTFS_EMPTY)) return -LINUX_EINVAL;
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
    if (!(fs->mounts[node.mount].flags & ROOTFS_WRITABLE) &&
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

// The sandbox keeps the worker from listing a directory. Return a complete
// snapshot of getdents64 records. A one-shot walk can consume a pipe;
// only an open directory needs a seekable file. Use the same filters.
static int list_entries(const Rootfs *fs, RootfsNode node, int *file, RootfsReply *small, uint64_t capacity) {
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
    FILE *output = small ? NULL : tmpfile();
    if (!small && !output) error = failure();
    unsigned char *large = NULL;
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
                if (small) {
                    if (position > capacity || position > KERNEL_LISTING_ONESHOT) {
                        error = -LINUX_EOVERFLOW;
                        break;
                    }
                    if (!large && position > sizeof(small->records)) {
                        large = malloc(KERNEL_LISTING_ONESHOT);
                        if (!large) { error = -LINUX_EOVERFLOW; break; }
                        memcpy(large, small->records, position - length);
                    }
                    memcpy((large ? large : small->records) + position - length, records + at, length);
                } else if (fwrite(records + at, 1, length, output) != length) {
                    error = -LINUX_EIO;
                    break;
                }
            }
            at += length;
        }
    }
    if (small) {
        guest_resource_close(opened.resource);
        // Publish only a complete listing. A short nonblocking write discards
        // the pipe and lets the caller fall back before consuming any names.
        if (!error && large && (*file = rootfs_payload_pipe(large, (size_t)position, NULL, 0)) < 0)
            error = -LINUX_EOVERFLOW;
        free(large);
        if (!error) small->outcome = (int)position;
        return error;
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

static int lookup_entry(const Rootfs *fs, RootfsNode node, const char *path, int want_node, KernelStat *out, int *file) {
    void *dir = mount_fs(fs, node);
    KernelFsNode at = fs_node(fs, node);
    // One name of the directory, which cannot leave the mount.
    if (!*path || strchr(path, '/') || !strcmp(path, ".") || !strcmp(path, "..")) return -LINUX_EINVAL;
    if (!strcmp(path, "launchd.plist")) {
        const char *override = getenv("ELFRUN_LAUNCHD_PLIST");
        if (override && *override) {
            int err = dir_fs_ops.stat(mount_fs(fs, (RootfsNode){-1, ROOT_MOUNT}),
                                      (KernelFsNode){.handle = (uintptr_t)(intptr_t)-1},
                                      override, 0, out);
            if (!err) {
                out->uid = 0;
                out->gid = 0;
            }
            return err;
        }
    }
    KernelFsNode child = {.handle = (uintptr_t)(intptr_t)-1};
    // read_dir_flags below validates the upper's attribute. Do not fetch it twice.
    int error = dir_fs_ops.lookup_identity(dir, at, path, out, want_node ? &child : NULL);
    if (!error && (S_ISDIR(out->mode) || S_ISREG(out->mode))) {
        if (S_ISDIR(out->mode) && want_node && (intptr_t)child.handle >= 0) {
            int fd = (int)(intptr_t)child.handle;
            if (fs->mounts[node.mount].flags & ROOTFS_UPPER) {
                RootfsDirFlagsCtx ctx = {.fd = fd};
                error = kernel_dir_flags_resolve(out, rootfs_read_dir_flags_fd_cb, &ctx, &out->file_flags);
            }
            if (error) close(fd);
            else *file = fd;
        } else if (fs->mounts[node.mount].flags & ROOTFS_UPPER) {
            RootfsDirFlagsCtx ctx = {.fs = fs, .node = node, .path = path};
            error = kernel_dir_flags_resolve(out, rootfs_read_dir_flags_at_cb, &ctx, &out->file_flags);
            if (error && (intptr_t)child.handle >= 0) close((int)(intptr_t)child.handle);
            else if (!error && (intptr_t)child.handle >= 0) *file = (int)(intptr_t)child.handle;
        } else {
            error = dir_flags_at(fs, node, path, 1, &out->file_flags);
            if (error && (intptr_t)child.handle >= 0) close((int)(intptr_t)child.handle);
            else if (!error && (intptr_t)child.handle >= 0) *file = (int)(intptr_t)child.handle;
        }
    } else if (!error && (intptr_t)child.handle >= 0) {
        *file = (int)(intptr_t)child.handle;
    }
    return error;
}

// Use exactly the same single-name lookup as the worker. Intermediate
// directory descriptors stay here and are released as the walk advances.
typedef struct {
    const Rootfs *fs;
    int mount;
} ProbeLayer;

static int probe_lookup(void *opaque, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    const ProbeLayer *layer = opaque;
    RootfsNode node = {(int)(intptr_t)dir.handle, layer->mount};
    int fd = -1;
    int error = lookup_entry(layer->fs, node, name, child != NULL, out, &fd);
    if (error) return error;
    if (child && S_ISDIR(out->mode)) {
        if (fd < 0) return -LINUX_EIO;
        *child = (KernelFsNode){.handle = (uintptr_t)fd};
    } else if (fd >= 0) close(fd);
    return 0;
}

static int64_t probe_readlink(void *opaque, KernelFsNode dir, const char *name, char *out, size_t cap) {
    const ProbeLayer *layer = opaque;
    RootfsNode node = {(int)(intptr_t)dir.handle, layer->mount};
    return dir_fs_ops.readlink(mount_fs(layer->fs, node), fs_node(layer->fs, node), name, out, cap);
}

static void probe_release(void *opaque, KernelFsNode node) {
    (void)opaque;
    close((int)node.handle);
}

// The overlay has checked every component for dots and reserved names.
// Refuse links in every position. Leave virtual entries to lookup_entry.
static int probe_descend(void *opaque, KernelFsNode dir, const char *path, KernelFsNode *child) {
    const ProbeLayer *layer = opaque;
    if (layer->mount != ROOT_MOUNT || strstr(path, "launchd.plist")) return KERNEL_FS_WALK;
#ifdef O_SEARCH
    int flags = O_SEARCH | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC;
#else
    int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC;
#endif
    int fd = openat((int)dir.handle, path, flags);
    if (fd < 0) return KERNEL_FS_WALK;
    *child = (KernelFsNode){.handle = (uintptr_t)fd};
    return 0;
}

static const KernelFsOps probe_ops = {
    .lookup = probe_lookup, .readlink = probe_readlink, .node_release = probe_release, .descend = probe_descend,
};

static int answer_xattr(const Rootfs *fs, const RootfsRequest *request, RootfsReply *reply, int *file) {
    RootfsNode node = request->nodes[0];
    int by_fd = request->query == ROOTFS_XATTR_FD;
    if (by_fd && node.fd < 0) return -LINUX_EBADF;
    KernelXattrOperation op = (KernelXattrOperation)request->mode;
    if ((op == KXATTR_SET || op == KXATTR_REMOVE) && !(fs->mounts[node.mount].flags & ROOTFS_WRITABLE))
        return -LINUX_EROFS;
    const char *name = by_fd ? request->paths[0] : request->paths[1];
    if (op != KXATTR_LIST && (!*name || strlen(name) > XATTR_MAXNAMELEN)) return -LINUX_EINVAL;
    size_t cap = (op == KXATTR_GET || op == KXATTR_LIST) ? (size_t)request->flags : 0;
    if (cap > KXATTR_VALUE_MAX) cap = KXATTR_VALUE_MAX;
    void *buffer = NULL;
    if (op == KXATTR_GET || op == KXATTR_LIST) {
        if (cap && !(buffer = malloc(cap))) return -LINUX_ENOMEM;
    } else if (op == KXATTR_SET) {
        if (request->xattr_size > KXATTR_VALUE_MAX) return -LINUX_E2BIG;
        buffer = (void *)request->xattr_value;
    }
    int64_t res;
    if (by_fd) {
        res = host_file_fd_xattr(node.fd, op, name, buffer,
                                 op == KXATTR_SET ? request->xattr_size : cap, (unsigned)request->flags);
    } else {
        void *dir = mount_fs(fs, node);
        KernelFsNode at = fs_node(fs, node);
        int nofollow = request->uid != 0;
        switch (op) {
        case KXATTR_GET:
            res = dir_fs_ops.getxattr(dir, at, request->paths[0], nofollow, name, buffer, cap);
            break;
        case KXATTR_LIST:
            res = dir_fs_ops.listxattr(dir, at, request->paths[0], nofollow, buffer, cap);
            break;
        case KXATTR_SET:
            res = dir_fs_ops.setxattr(dir, at, request->paths[0], nofollow, name, buffer,
                                      request->xattr_size, (int)request->flags);
            break;
        case KXATTR_REMOVE:
            res = dir_fs_ops.removexattr(dir, at, request->paths[0], nofollow, name);
            break;
        default:
            res = -LINUX_EINVAL;
            break;
        }
    }
    int error = res < 0 ? (int)res : 0;
    if (!error && (op == KXATTR_GET || op == KXATTR_LIST)) {
        reply->xattr.size = (uint64_t)res;
        if (cap && res > 0) {
            if ((size_t)res > cap) {
                error = -LINUX_ERANGE;
            } else if ((size_t)res <= sizeof(reply->xattr.data)) {
                memcpy(reply->xattr.data, buffer, (size_t)res);
            } else if ((*file = rootfs_payload_file(buffer, (size_t)res)) < 0) {
                error = failure();
            }
        }
    }
    if (op == KXATTR_GET || op == KXATTR_LIST) free(buffer);
    return error;
}

static int reply_xattr_payload(RootfsReply *reply, int *file, const void *buffer, size_t size, size_t capacity) {
    if (!capacity || !size) {
        reply->outcome = 0;
        reply->xattr_size = (uint64_t)size;
        return 0;
    }
    if (size <= sizeof(reply->records)) {
        memcpy(reply->records, buffer, size);
        reply->outcome = (int)size;
        *file = -1;
        return 0;
    }
    reply->outcome = 0;
    int pipe_fd = rootfs_payload_pipe(buffer, size, NULL, 0);
    if (pipe_fd >= 0) {
        *file = pipe_fd;
        reply->xattr_size = (uint64_t)size;
        return 0;
    }
    FILE *output = tmpfile();
    if (!output) return failure();
    int error = 0;
    if (fwrite(buffer, 1, size, output) != size) error = -LINUX_EIO;
    else if (fflush(output) || (*file = fcntl(fileno(output), F_DUPFD_CLOEXEC, 0)) < 0)
        error = failure();
    else if (lseek(*file, 0, SEEK_SET) < 0) {
        error = failure();
        close(*file);
        *file = -1;
    }
    fclose(output);
    if (!error) reply->xattr_size = (uint64_t)size;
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
        if (node.mount != ROOT_MOUNT || (fs->mounts[ROOT_MOUNT].flags & ROOTFS_WRITABLE) || !sealed_code_source(node.fd))
            return -LINUX_EACCES;
        int verified = request->query == ROOTFS_MEASURE_PLATFORM_CODE
            ? verify_open_code(fs, node.fd, &APPLE_PLATFORM_POLICY, MAXIMUM_BOOT_CODE, reply->code_digest)
            : verify_library_text(fs, node.fd, request->flags, request->mode);
        return verified ? 0 : -LINUX_EACCES;
    }
    case ROOTFS_XATTR:
    case ROOTFS_XATTR_FD:
        return answer_xattr(fs, request, reply, file);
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
        if (!error) error = reply_xattr_payload(reply, file, buffer, (size_t)size, capacity);
        free(buffer);
        return error;
    }
    case ROOTFS_GETXATTR:
    case ROOTFS_LISTXATTR: {
        if (request->flags > 65536) return -LINUX_EINVAL;
        if (request->query == ROOTFS_GETXATTR && (!request->paths[1] || !*request->paths[1] || strlen(request->paths[1]) > XATTR_MAXNAMELEN))
            return -LINUX_EINVAL;
        size_t capacity = (size_t)request->flags;
        void *buffer = capacity ? malloc(capacity) : NULL;
        if (capacity && !buffer) return -LINUX_ENOMEM;
        int64_t size = request->query == ROOTFS_GETXATTR
                           ? dir_fs_ops.getxattr(dir, at, path, request->mode != 0, request->paths[1], buffer, capacity)
                           : dir_fs_ops.listxattr(dir, at, path, request->mode != 0, (char *)buffer, capacity);
        int error = size < 0 ? (int)size : 0;
        if (!error && capacity && (size_t)size > capacity) error = -LINUX_ERANGE;
        if (!error) error = reply_xattr_payload(reply, file, buffer, (size_t)size, capacity);
        free(buffer);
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
        if (!error && (S_ISDIR(reply->stat.mode) || S_ISREG(reply->stat.mode)))
            error = dir_flags_at(fs, node, path, nonzero, &reply->stat.file_flags);
        return error;
    }
    case ROOTFS_STAT_WHOLE: {
        // The mount covers its own name. Check only its parent on the
        // overlay, freshly, before doing the usual stat on the mounted fs.
        int crossing = request->mode == ROOTFS_TREE_PARENT;
        if (crossing) {
            if (node.mount < 2 || node.fd >= 0 || !(fs->mounts[1].flags & ROOTFS_UPPER) ||
                ((fs->mounts[0].flags | fs->mounts[1].flags) &
                 (ROOTFS_PACK | ROOTFS_PACK_URL | ROOTFS_EMPTY | ROOTFS_IMMUTABLE))) return -LINUX_EINVAL;
            ProbeLayer upper = {fs, 1}, lower = {fs, ROOT_MOUNT};
            KernelFsNode root = {.handle = (uintptr_t)(intptr_t)-1};
            KernelFsLayer above = {&probe_ops, &upper, root}, below = {&probe_ops, &lower, root};
            KernelStat parent;
            if (kernel_overlayfs_stat_tree(above, below, 0, request->paths[1], KERNEL_TREE_SEARCH_ALL,
                                           &parent, NULL, NULL) || !S_ISDIR(parent.mode)) {
                reply->outcome = KERNEL_FS_WALK;
                return 0;
            }
        }
        KernelFsLink link;
        int result = !dir_fs_ops.stat_whole ? KERNEL_FS_WALK
                                            : dir_fs_ops.stat_whole(dir, at, path, nonzero, &reply->stat, &link);
        if (!result && (S_ISDIR(reply->stat.mode) || S_ISREG(reply->stat.mode)))
            result = dir_flags_at(fs, node, path, nonzero, &reply->stat.file_flags);
        if (crossing && result == -LINUX_ENOENT) {
            reply->outcome = result;
            return 0;
        }
        return whole_reply(result, &link, reply);
    }
    case ROOTFS_LOOKUP: return lookup_entry(fs, node, path, nonzero, &reply->stat, file);
    case ROOTFS_OVERLAY_OPEN_READ:
    case ROOTFS_OVERLAY_OPEN_DIR:
    case ROOTFS_OVERLAY_STAT: {
        if (node.mount != ROOT_MOUNT || node.fd >= 0 || request->flags > UINT32_MAX || fs->count < 2 ||
            !(fs->mounts[1].flags & ROOTFS_UPPER) ||
            ((fs->mounts[0].flags | fs->mounts[1].flags) & (ROOTFS_PACK | ROOTFS_PACK_URL | ROOTFS_EMPTY | ROOTFS_IMMUTABLE)))
            return -LINUX_EINVAL;
        ProbeLayer upper = {fs, 1}, lower = {fs, ROOT_MOUNT};
        KernelFsNode root = {.handle = (uintptr_t)(intptr_t)-1};
        KernelFsLayer above = {&probe_ops, &upper, root}, below = {&probe_ops, &lower, root};
        KernelFsNode child;
        int opening = request->query != ROOTFS_OVERLAY_STAT;
        unsigned flags = request->mode & (KERNEL_TREE_SEARCH_ALL | KERNEL_TREE_NOFOLLOW);
        if (!opening) flags |= request->mode & KERNEL_TREE_READLINK;
        if (!opening && (request->mode & ROOTFS_TREE_VOLUME)) {
            reply->outcome = kernel_overlayfs_volume_tree(above, below, path, flags, &reply->volume.device,
                                                          &reply->volume.prefix);
            return 0;
        }
        char *redirect = request->mode & ROOTFS_TREE_REDIRECT ? reply->path : NULL;
        unsigned layer = 1;
        reply->outcome = opening
                             ? kernel_overlayfs_open_tree_probe(above, below, (uint32_t)request->flags, path, flags,
                                                                &reply->stat, &child, &layer, redirect)
                             : kernel_overlayfs_stat_tree(above, below, (uint32_t)request->flags, path, flags,
                                                          &reply->stat, NULL, redirect);
        if (opening && !reply->outcome) {
            if (request->query == ROOTFS_OVERLAY_OPEN_DIR && !S_ISDIR(reply->stat.mode)) {
                probe_release(layer ? &lower : &upper, child);
                reply->outcome = -LINUX_ENOTDIR;
            } else {
                reply->layer = layer;
                *file = (int)child.handle;
            }
        }
        return 0;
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
    case ROOTFS_LIST: return list_entries(fs, node, file, NULL, 0);
    case ROOTFS_LIST_SMALL: return list_entries(fs, node, file, reply, request->flags);
    default: break;
    }
    // The rest change the mount.
    if (!(fs->mounts[node.mount].flags & ROOTFS_WRITABLE)) return -LINUX_EROFS;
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
    case ROOTFS_SETXATTR: {
        if (!request->paths[1] || !*request->paths[1] || strlen(request->paths[1]) > XATTR_MAXNAMELEN ||
            request->flags > 65536)
            return -LINUX_EINVAL;
        size_t size = (size_t)request->flags;
        void *buffer = size ? malloc(size) : NULL;
        if (size && !buffer) return -LINUX_ENOMEM;
        int error = 0;
        if (size) {
            if (request->nodes[1].fd < 0) error = -LINUX_EBADF;
            else {
                int rerr = rootfs_read_payload(request->nodes[1].fd, buffer, size);
                if (rerr) error = -linux_errno_from_posix(rerr);
            }
        }
        if (!error)
            error = dir_fs_ops.setxattr(dir, at, path, (request->mode & 1u) != 0,
                                        request->paths[1], buffer, size, (int)((request->mode >> 1) & 3u));
        free(buffer);
        return error;
    }
    case ROOTFS_REMOVEXATTR:
        if (!request->paths[1] || !*request->paths[1] || strlen(request->paths[1]) > XATTR_MAXNAMELEN)
            return -LINUX_EINVAL;
        return dir_fs_ops.removexattr(dir, at, path, request->mode != 0, request->paths[1]);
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
        return host_owner_chmod_at(node.fd, ".", 0, request->mode);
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
    // Only creation queries depend on umask; skipping umask() on read-only queries avoids
    // serializing all VFS shard threads on the host kernel's process umask lock.
    int needs_umask = request->query == ROOTFS_MKDIR || request->query == ROOTFS_MKNOD ||
                      request->query == ROOTFS_CREATE || request->query == ROOTFS_SYMLINK;
    if (!needs_umask) return answer(fs, request, reply, file);
    mode_t mask = umask(0);
    int error = answer(fs, request, reply, file);
    if (mask) umask(mask);
    return error;
}

