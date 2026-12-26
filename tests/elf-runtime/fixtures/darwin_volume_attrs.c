#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    uint32_t size;
    vol_capabilities_attr_t capabilities;
    unsigned char uuid[16];
    vol_attributes_attr_t attributes;
} VolumeReply;

// CoreServices resolves the boot volume using this exact mix of common
// and directory attributes. The variable path follows the fixed fields.
static int check_mount_status(const char *path, uint32_t expected) {
    struct attrlist request = {
        .bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_DEVID | ATTR_CMN_OBJTYPE | ATTR_CMN_FULLPATH,
        .dirattr = ATTR_DIR_MOUNTSTATUS,
    };
    struct {
        uint32_t size, dev, type;
        attrreference_t path;
        uint32_t mount;
        char bytes[1024];
    } reply = {0};
    if (getattrlist(path, &request, &reply, sizeof(reply), FSOPT_NOFOLLOW | FSOPT_ATTR_CMN_EXTENDED) ||
        reply.type != 2 || reply.mount != expected ||
        reply.path.attr_dataoffset != sizeof(attrreference_t) + sizeof(uint32_t) ||
        reply.path.attr_length != strlen(path) + 1 || memcmp(reply.bytes, path, strlen(path) + 1)) return 1;
    int fd = open(path, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return 1;
    request.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_OBJTYPE;
    struct { uint32_t size; attribute_set_t set; uint32_t type, mount; } result = {0};
    int error = fgetattrlist(fd, &request, &result, sizeof(result), 0);
    close(fd);
    return error || result.size != sizeof(result) || result.set.dirattr != ATTR_DIR_MOUNTSTATUS ||
           result.type != 2 || result.mount != expected;
}

// Foundation asks for this set before it atomically replaces a cache file.
// Rejecting the file selector even on an absent path prevents first writes.
static int check_file_links(void) {
    const char path[] = "/bin/ls";
    struct attrlist request = {
        .bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_OBJTYPE | ATTR_CMN_ACCESSMASK | ATTR_CMN_FULLPATH,
        .fileattr = ATTR_FILE_LINKCOUNT,
    };
    struct {
        uint32_t size, type, mode;
        attrreference_t path;
        uint32_t links;
        char bytes[1024];
    } reply = {0};
    if (!getattrlist("/bin/vmia-missing-cache-entry", &request, &reply, sizeof(reply), FSOPT_NOFOLLOW) ||
        errno != ENOENT) return 1;
    struct stat st;
    if (lstat(path, &st) || getattrlist(path, &request, &reply, sizeof(reply), FSOPT_NOFOLLOW) ||
        reply.type != 1 || reply.mode != st.st_mode || reply.links != st.st_nlink ||
        reply.path.attr_dataoffset != sizeof(attrreference_t) + sizeof(uint32_t) ||
        reply.path.attr_length != sizeof(path) || memcmp(reply.bytes, path, sizeof(path))) return 2;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 3;
    request.commonattr = 0;
    struct { uint32_t size, links; } only = {0};
    int error = fgetattrlist(fd, &request, &only, sizeof(only), 0);
    close(fd);
    if (error || only.size != sizeof(only) || only.links != st.st_nlink) return 4;
    request.commonattr = ATTR_CMN_RETURNED_ATTRS;
    struct { uint32_t size; attribute_set_t set; uint32_t links; } selected = {0};
    if (getattrlist(path, &request, &selected, sizeof(selected), 0) ||
        selected.set.fileattr != ATTR_FILE_LINKCOUNT || selected.links != st.st_nlink) return 5;
    if (getattrlist("/", &request, &selected, sizeof(selected), 0) ||
        selected.set.fileattr || selected.size != sizeof(uint32_t) + sizeof(attribute_set_t)) return 6;
    return 0;
}

static int check_capabilities(void) {
    struct attrlist request = {.bitmapcount = ATTR_BIT_MAP_COUNT, .volattr = ATTR_VOL_CAPABILITIES};
    struct { uint32_t size; vol_capabilities_attr_t caps; } reply = {0};
    return getattrlist("/", &request, &reply, sizeof(reply), 0) || reply.size != sizeof(reply) ||
           !(reply.caps.capabilities[VOL_CAPABILITIES_INTERFACES] & VOL_CAP_INT_ATTRLIST);
}

// XNU packs ATTR_VOL_SPACEUSED right after ATTR_VOL_SPACEAVAIL (before MINALLOCATION),
// and ATTR_VOL_QUOTA_SIZE / RESERVED_SIZE / ATTRIBUTES before FSTYPENAME / FSSUBTYPE / OWNER.
// TimeMachine.AttrList.get (called by lsd during _LSBindingCreateWithURL) relies on this exact
// layout; shifting it turns ATTR_VOL_CAPABILITIES into FSTYPENAME's attr_dataoffset and crashes lsd.
static int check_vol_packing_order(void) {
    struct attrlist request = {
        .bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_DEVID,
        .volattr = ATTR_VOL_INFO | ATTR_VOL_FSTYPE | ATTR_VOL_SIZE | ATTR_VOL_SPACEFREE |
                   ATTR_VOL_SPACEAVAIL | ATTR_VOL_SPACEUSED | ATTR_VOL_MINALLOCATION |
                   ATTR_VOL_MOUNTFLAGS | ATTR_VOL_CAPABILITIES | ATTR_VOL_ATTRIBUTES |
                   ATTR_VOL_FSTYPENAME | ATTR_VOL_FSSUBTYPE | ATTR_VOL_OWNER,
    };
    struct __attribute__((packed)) {
        uint32_t size;
        attribute_set_t returned;
        dev_t dev;
        uint32_t fstype;
        off_t vol_size;
        off_t spacefree;
        off_t spaceavail;
        off_t spaceused;
        off_t minalloc;
        uint32_t mountflags;
        vol_capabilities_attr_t caps;
        vol_attributes_attr_t attrs;
        attrreference_t fstypename;
        uint32_t fssubtype;
        uid_t owner;
        char strings[256];
    } reply = {0};
    if (getattrlist("/", &request, &reply, sizeof(reply), 0) != 0) return 1;
    if (!(reply.caps.capabilities[VOL_CAPABILITIES_INTERFACES] & VOL_CAP_INT_ATTRLIST)) return 2;
    if (!(reply.attrs.validattr.volattr & ATTR_VOL_FSTYPENAME)) return 3;
    if (reply.fstypename.attr_dataoffset < (int32_t)(sizeof(attrreference_t) + sizeof(uint32_t) + sizeof(uid_t)) ||
        reply.fstypename.attr_length < 2 || reply.fstypename.attr_length > 64) return 4;
    const char *fsname = (const char *)&reply.fstypename + reply.fstypename.attr_dataoffset;
    if (fsname[0] == '\0' || fsname[reply.fstypename.attr_length - 1] != '\0') return 5;
    return 0;
}

// Reproduce the HomeNode lookup without relying on an active GUI session.
static int check_directory_url(const char *path, const char *expected_volume) {
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), true);
    if (!url) return 1;
    CFTypeRef identifier = NULL;
    CFURLRef volume = NULL;
    UInt8 name[1024];
    int ok = CFURLCopyResourcePropertyForKey(url, kCFURLFileResourceIdentifierKey, &identifier, NULL) && identifier &&
             CFURLCopyResourcePropertyForKey(url, kCFURLVolumeURLKey, &volume, NULL) && volume &&
             CFURLGetFileSystemRepresentation(volume, true, name, sizeof(name)) &&
             !strcmp((const char *)name, expected_volume);
    if (identifier) CFRelease(identifier);
    if (volume) CFRelease(volume);
    CFRelease(url);
    if (!ok) fprintf(stderr, "Incorrect file or volume identity for %s\n", path);
    return !ok;
}

// Follow intermediate symlinks, honor NOFOLLOW at the leaf and preserve
// missing-entry and trailing-slash errors in the metadata-only path.
static int check_path_resolution(void) {
    struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT,
                            .commonattr = ATTR_CMN_OBJTYPE | ATTR_CMN_FULLPATH};
    struct { uint32_t size, type; attrreference_t ref; char name[1024]; } out = {0};
    if (getattrlist("/var", &list, &out, sizeof(out), FSOPT_NOFOLLOW) ||
        out.type != 5 || strcmp(out.name, "/var")) return 1;
    if (getattrlist("/var", &list, &out, sizeof(out), 0) ||
        out.type != 2 || strcmp(out.name, "/private/var")) return 1;
    if (getattrlist("/var/../var", &list, &out, sizeof(out), FSOPT_NOFOLLOW) ||
        out.type != 2 || strcmp(out.name, "/private/var")) return 1;
    if (!getattrlist("/bin/ls/", &list, &out, sizeof(out), 0) || errno != ENOTDIR) return 1;
    return !getattrlist("/System/.vmia-missing-attribute-test", &list, &out, sizeof(out), 0) || errno != ENOENT;
}

static int check_directory_fields(void) {
    struct attrlist request = {.bitmapcount = ATTR_BIT_MAP_COUNT, .dirattr = ATTR_DIR_MOUNTSTATUS};
    uint32_t reply[32] = {0};
    if (getattrlist("/bin/ls", &request, reply, sizeof(reply), 0) || reply[0] != sizeof(uint32_t)) return 1;
    if (!getattrlist("/", &request, reply, sizeof(reply), FSOPT_PACK_INVAL_ATTRS) || errno != EINVAL) return 1;
    request.volattr = ATTR_VOL_CAPABILITIES;
    return !getattrlist("/", &request, reply, sizeof(reply), 0) || errno != EINVAL;
}

// A writable overlay must preserve distinct backing volumes, including
// directory identities when a directory exists in both layers.
static int check_volume_identity(void) {
    const char *paths[] = {"/", "/System/Volumes/Preboot", "/System", "/bin/ls"};
    struct stat root = {0};
    struct statfs root_fs = {0};
    if (stat("/", &root) || statfs("/", &root_fs)) return 1;
    for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
        struct stat st = {0}, opened = {0};
        struct statfs fs = {0}, opened_fs = {0};
        struct attrlist request = {.bitmapcount = ATTR_BIT_MAP_COUNT,
                                   .commonattr = ATTR_CMN_DEVID | ATTR_CMN_FILEID};
        struct { uint32_t length; dev_t device; uint64_t ino; } reply = {0};
        const char *path = paths[i];
        if (stat(path, &st)) {
            if (i == 1 && errno == ENOENT) continue;
            return 1;
        }
        if (i == 1 && check_mount_status(path, DIR_MNTSTATUS_MNTPOINT)) {
            fputs("Nested volume mount status missing\n", stderr);
            return 1;
        }
        int fd = open(path, O_RDONLY);
        if (fd < 0) return 1;
        int error = fstat(fd, &opened) || fstatfs(fd, &opened_fs) || statfs(path, &fs) ||
                    getattrlist(path, &request, &reply, sizeof(reply), 0);
        close(fd);
        if (error || st.st_dev != opened.st_dev || st.st_ino != opened.st_ino ||
            st.st_dev != reply.device || st.st_ino != reply.ino ||
            memcmp(&fs.f_fsid, &opened_fs.f_fsid, sizeof(fs.f_fsid)) ||
            (i == 1 && (!memcmp(&fs.f_fsid, &root_fs.f_fsid, sizeof(fs.f_fsid)) ||
                        strcmp(fs.f_mntonname, path) || strcmp(opened_fs.f_mntonname, path))) ||
            (i == 1 ? st.st_dev == root.st_dev : st.st_dev != root.st_dev)) {
            fprintf(stderr, "Inconsistent volume identity at %s\n", path);
            return 1;
        }
    }
    return 0;
}

static int check_directory_inode(void) {
    struct stat st;
    if (stat("/System", &st)) return 1;
    DIR *dir = opendir("/");
    if (!dir) return 1;
    int found = 0;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (!strcmp(entry->d_name, "System")) {
            found = entry->d_ino == st.st_ino;
            break;
        }
    }
    closedir(dir);
    return !found;
}

// Link text is returned verbatim, even through an intermediate alias,
// when the target is absent and when the caller provides a short buffer.
static int check_link_text(const char *base) {
    char link[1024], alias[1024], nested[1024], text[32], relative[1024];
    const char raw[] = "../missing";
    if (strlen(base) + sizeof("/alias/link") > sizeof(nested)) return 1;
    snprintf(link, sizeof(link), "%s/link", base);
    snprintf(alias, sizeof(alias), "%s/alias", base);
    snprintf(nested, sizeof(nested), "%s/alias/link", base);
    snprintf(relative, sizeof(relative), "..%s", strrchr(base, '/'));
    if (symlink(relative, alias)) return 1;
    int failed = 1;
    if (!symlink(raw, link)) {
        struct stat st;
        memset(text, '#', sizeof(text));
        failed = lstat(nested, &st) || !S_ISLNK(st.st_mode) ||
                 readlink(nested, text, 3) != 3 || memcmp(text, "../#", 4) ||
                 readlink(link, text, sizeof(text)) != (ssize_t)sizeof(raw) - 1 ||
                 memcmp(text, raw, sizeof(raw) - 1) || text[sizeof(raw) - 1] != '#';
        int fd = open(nested, O_RDONLY | O_NOFOLLOW);
        if (fd >= 0 || errno != ELOOP) failed = 1;
        if (fd >= 0) close(fd);
        if (unlink(link)) failed = 1;
        if (mkdir(link, 0700)) failed = 1;
        else {
            fd = open(nested, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
            if (fd < 0 || close(fd)) failed = 1;
            if (rmdir(link)) failed = 1;
        }
    }
    if (unlink(alias)) failed = 1;
    return failed;
}

// Compare a retained descriptor to a replacement at the same name. Keep
// the first directory alive so the two inode numbers cannot be recycled.
static int check_live_directory(const char *base) {
    char path[1024], moved[1024];
    int n = snprintf(path, sizeof(path), "%s/vmia-test-XXXXXX", base);
    if (n < 0 || (size_t)n + sizeof(".old") > sizeof(moved) || !mkdtemp(path)) return 1;
    strcpy(moved, path);
    strcat(moved, ".old");
    int fd = open(path, O_RDONLY | O_DIRECTORY);
    int failed = 1, renamed = 0, replaced = 0;
    struct attrlist request = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_DEVID | ATTR_CMN_FILEID};
    struct { uint32_t size; dev_t dev; uint64_t ino; } before, after, retained;
    if (fd < 0 || check_link_text(path) || getattrlist(path, &request, &before, sizeof(before), 0) ||
        rename(path, moved)) goto done;
    renamed = 1;
    if (mkdir(path, 0700)) goto done;
    replaced = 1;
    if (getattrlist(path, &request, &after, sizeof(after), 0) ||
        fgetattrlist(fd, &request, &retained, sizeof(retained), 0) ||
        before.size != sizeof(before) || memcmp(&before, &retained, sizeof(before)) ||
        (before.dev == after.dev && before.ino == after.ino)) goto done;
    request.commonattr = ATTR_CMN_ACCESSMASK;
    struct { uint32_t size, mode; } permissions;
    if (fchmod(fd, 0750) || fgetattrlist(fd, &request, &permissions, sizeof(permissions), 0) ||
        (permissions.mode & 0777) != 0750) goto done;
    failed = 0;
done:
    if (fd >= 0) close(fd);
    if (replaced && rmdir(path)) failed = 1;
    if (rmdir(renamed ? moved : path)) failed = 1;
    return failed;
}

// A read-only lower file must disappear as soon as the upper acquires
// a whiteout or an opaque parent. These names are made by the host fixture.
static int check_merged_paths(void) {
    struct stat st;
    if (stat("/System/Library/CoreServices/Finder.app", &st) || !S_ISDIR(st.st_mode)) return 1;
    if (!stat("/bin/ls", &st) || errno != ENOENT) return 2;
    if (!stat("/usr/bin/true", &st) || errno != ENOENT) return 3;
    if (stat("/usr/bin/upper-only", &st) || !S_ISREG(st.st_mode)) return 4;
    if (stat("/System/Library/../Library/CoreServices/Finder.app", &st) || !S_ISDIR(st.st_mode)) return 5;
    if (stat("/var/db", &st) || !S_ISDIR(st.st_mode)) return 6;
    if (stat("/System/Library/cross/dir", &st) || !S_ISDIR(st.st_mode)) return 7;
    struct statfs fs;
    if (!statfs("/bin/ls", &fs) || errno != ENOENT) return 8;
    if (!statfs("/usr/bin/true", &fs) || errno != ENOENT) return 9;
    if (statfs("/usr/bin/upper-only", &fs) || statfs("/var/db", &fs)) return 10;
    if (statfs("/System/Library/cross/dir", &fs) || strcmp(fs.f_mntonname, "/System/Library/cross")) return 11;
    return 0;
}

// A file or subdirectory several components below a mount. Compare the
// pathname and the retained descriptor to the volume root, including its name.
static int check_descendant(const char *name, const char *root) {
    struct stat st, top;
    struct statfs by_name, by_fd, volume;
    int fd = open(name, O_RDONLY);
    if (fd < 0) return 1;
    int error = fstat(fd, &st) || stat(root, &top) || statfs(root, &volume) ||
                statfs(name, &by_name) || fstatfs(fd, &by_fd);
    close(fd);
    return error || st.st_dev != top.st_dev ||
           memcmp(&by_name.f_fsid, &volume.f_fsid, sizeof(volume.f_fsid)) ||
           memcmp(&by_fd.f_fsid, &volume.f_fsid, sizeof(volume.f_fsid)) ||
           strcmp(by_name.f_mntonname, root) || strcmp(by_fd.f_mntonname, root);
}

// CoreServices looks up volume metadata by the fsid returned by getfsstat.
static int check_mount_ids(void) {
    struct statfs mounts[32];
    struct { uint32_t size; unsigned char uuid[16]; } volumes[32] = {0}, descriptor;
    // Neither a short read nor an earlier count may truncate a later snapshot.
    struct statfs first;
    if (getfsstat(&first, sizeof(first), MNT_NOWAIT) != 1 || strcmp(first.f_mntonname, "/")) return 1;
    int count = getfsstat(NULL, 0, MNT_NOWAIT);
    if (count <= 0 || count != getfsstat(mounts, sizeof(mounts), MNT_NOWAIT)) return 1;
    if (getfsstat(&first, sizeof(first), MNT_NOWAIT) != 1 || strcmp(first.f_mntonname, "/") ||
        getfsstat(NULL, 0, MNT_WAIT) != count || getfsstat(mounts, sizeof(mounts), MNT_NOWAIT) != count) return 1;
    // DesktopServices resolves a node through the enumerated mount, even
    // when statfs can already identify its backing filesystem by path.
    const char *preboot = "/System/Volumes/Preboot";
    struct statfs nested;
    if (!statfs(preboot, &nested) && !strcmp(nested.f_mntonname, preboot)) {
        int found = 0;
        for (int i = 0; i < count; ++i)
            if (!strcmp(mounts[i].f_mntonname, preboot) &&
                !memcmp(&mounts[i].f_fsid, &nested.f_fsid, sizeof(fsid_t))) found = 1;
        if (!found) {
            fputs("Preboot missing from getfsstat despite a distinct statfs mount\n", stderr);
            return 4;
        }
    }
    int devfs = 0, procfs = 0;
    int failed = 0;
    for (int i = 0; i < count; ++i) {
        const char *path = mounts[i].f_mntonname;
        devfs |= !strcmp(path, "/dev");
        procfs |= !strcmp(path, "/proc");
        struct stat st;
        for (int j = 0; j < i; ++j) {
            if (mounts[i].f_fsid.val[0] == mounts[j].f_fsid.val[0]) return 2;
        }
        struct attrlist request = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_FSID};
        struct { uint32_t size; fsid_t id; } reply = {0};
        struct statfs fs;
        int fd = open(path, O_RDONLY | O_DIRECTORY);
        if (fd < 0 || fstat(fd, &st) || st.st_dev != mounts[i].f_fsid.val[0] ||
            fstatfs(fd, &fs) || fgetattrlist(fd, &request, &reply, sizeof(reply), 0) ||
            reply.size != sizeof(reply) || memcmp(&reply.id, &fs.f_fsid, sizeof(fsid_t)) ||
            memcmp(&reply.id, &mounts[i].f_fsid, sizeof(fsid_t))) {
            fprintf(stderr, "Inconsistent descriptor volume identity at %s\n", path);
            failed = 1;
        }
        struct attrlist volume = {.bitmapcount = ATTR_BIT_MAP_COUNT, .volattr = ATTR_VOL_INFO | ATTR_VOL_UUID};
        if (getattrlist(path, &volume, &volumes[i], sizeof(volumes[i]), 0) ||
            volumes[i].size != sizeof(volumes[i]) || fd < 0 ||
            fgetattrlist(fd, &volume, &descriptor, sizeof(descriptor), 0) ||
            memcmp(&descriptor, &volumes[i], sizeof(descriptor))) {
            fprintf(stderr, "Volume UUID does not round trip at %s\n", path);
            failed = 1;
        }
        for (int j = 0; j < i; ++j) {
            if (!memcmp(volumes[j].uuid, volumes[i].uuid, sizeof(volumes[i].uuid))) {
                fprintf(stderr, "Shared UUID on distinct mounts %s and %s\n", mounts[j].f_mntonname, path);
                failed = 1;
            }
        }
        if (fd >= 0) close(fd);
        if (stat(path, &st) || st.st_dev != mounts[i].f_fsid.val[0] ||
            statfs(path, &fs) || getattrlist(path, &request, &reply, sizeof(reply), 0) ||
            reply.size != sizeof(reply) || memcmp(&reply.id, &fs.f_fsid, sizeof(fsid_t)) ||
            memcmp(&reply.id, &mounts[i].f_fsid, sizeof(fsid_t))) {
            fprintf(stderr, "Inconsistent mounted volume identity at %s\n", path);
            failed = 1;
        }
    }
    if (!devfs || !procfs) {
        fputs("Synthetic mounts missing from getfsstat\n", stderr);
        return 3;
    }
    return failed;
}

static int compare_times(const void *left, const void *right) {
    uint64_t a = *(const uint64_t *)left, b = *(const uint64_t *)right;
    return (a > b) - (a < b);
}

// Exercise count + fetch with an unchanged mount table. Scheduling noise
// makes the timing informational. Only consistency determines success.
static int measure_mounts(void) {
    struct statfs mounts[64];
    uint64_t times[100];
    int count = getfsstat(mounts, sizeof(mounts), MNT_NOWAIT);
    if (count <= 0) return 1;
    for (int i = 0; i < 100; ++i) {
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        if (getfsstat(NULL, 0, MNT_NOWAIT) != count ||
            getfsstat(mounts, sizeof(mounts), MNT_NOWAIT) != count) return 1;
        times[i] = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
    }
    qsort(times, 100, sizeof(times[0]), compare_times);
    printf("getfsstat count + fetch (%d mounts) median %.1f us, p95 %.1f us\n",
           count, (times[49] + times[50]) / 2000.0, times[94] / 1000.0);
    return 0;
}

// CoreServices asks for this legacy volume record while constructing a
// file bookmark. Missing legacy fields must not shift the capability words.
static int check_bookmark_volume(void) {
    struct attrlist query = {
        .bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_DEVID | ATTR_CMN_OBJTYPE | ATTR_CMN_OBJID | ATTR_CMN_PAROBJID |
                      ATTR_CMN_SCRIPT | ATTR_CMN_ACCESSMASK | ATTR_CMN_FLAGS,
        .volattr = ATTR_VOL_INFO | ATTR_VOL_SIGNATURE | ATTR_VOL_SIZE | ATTR_VOL_SPACEAVAIL |
                   ATTR_VOL_MINALLOCATION | ATTR_VOL_MOUNTFLAGS | ATTR_VOL_ENCODINGSUSED | ATTR_VOL_CAPABILITIES,
    };
#pragma pack(push, 4)
    struct {
        uint32_t size, device, type;
        fsobj_id_t object, parent;
        uint32_t encoding, mode, flags, signature;
        int64_t total, available, minimum;
        uint32_t mount_flags;
        uint64_t encodings;
        vol_capabilities_attr_t caps;
    } path, descriptor;
#pragma pack(pop)
    _Static_assert(sizeof(path) == 112, "4-byte volume attribute packing");
    unsigned options = FSOPT_NOFOLLOW | FSOPT_REPORT_FULLSIZE | FSOPT_ATTR_CMN_EXTENDED;
    int fd = open("/", O_RDONLY | O_DIRECTORY);
    if (fd < 0) return 1;
    int error = getattrlist("/", &query, &path, sizeof(path), options) ||
                fgetattrlist(fd, &query, &descriptor, sizeof(descriptor), options);
    close(fd);
    struct statfs fs;
    if (error || statfs("/", &fs) || path.size != sizeof(path) || descriptor.size != sizeof(descriptor) ||
        !fs.f_bsize || fs.f_iosize < (int64_t)fs.f_bsize || path.minimum != fs.f_bsize ||
        (uint64_t)path.total != (uint64_t)fs.f_bsize * fs.f_blocks ||
        path.device != descriptor.device || path.type || path.object.fid_objno || path.parent.fid_objno ||
        path.encoding != 0x7e || path.signature != 0x4244 || path.encodings != UINT64_MAX ||
        !path.minimum || !S_ISDIR(path.mode) ||
        !(path.caps.capabilities[VOL_CAPABILITIES_INTERFACES] & VOL_CAP_INT_ATTRLIST) ||
        memcmp(&path.caps, &descriptor.caps, sizeof(path.caps))) {
        fputs("Unexpected CoreServices volume attributes\n", stderr);
        return 1;
    }
    // Common volume attributes describe the volume root even if the
    // caller names a regular file on that volume.
    if (getattrlist("/bin/ls", &query, &descriptor, sizeof(descriptor), options) ||
        descriptor.mode != path.mode || descriptor.flags != path.flags) return 1;
    query.commonattr |= ATTR_CMN_RETURNED_ATTRS;
    for (int pack = 0; pack < 2; ++pack) {
        uint32_t words[(sizeof(path) + sizeof(attribute_set_t)) / sizeof(uint32_t)] = {0};
        if (getattrlist("/", &query, words, sizeof(words), options | (pack ? FSOPT_PACK_INVAL_ATTRS : 0)) ||
            words[0] != sizeof(words) ||
            words[1] != (query.commonattr & ~(ATTR_CMN_OBJTYPE | ATTR_CMN_OBJID | ATTR_CMN_PAROBJID)) ||
            words[2] != (query.volattr & ~(ATTR_VOL_INFO | ATTR_VOL_ENCODINGSUSED)) ||
            words[6] != path.device || words[pack ? 12 : 7] != path.encoding ||
            memcmp(words + (pack ? 25 : 18), &path.caps, sizeof(path.caps))) {
            fputs("Inconsistent returned volume attribute mask or layout\n", stderr);
            return 1;
        }
    }
    return 0;
}

// Time creation with fresh URLs, then resolve each bookmark outside the
// timed interval. Only correctness is a pass condition.
static int measure_bookmarks(void) {
    static const char path[] = "/System/Library/CoreServices/Finder.app/Contents/Info.plist";
    enum { COUNT = 7 };
    uint64_t times[COUNT];
    for (int i = -1; i < COUNT; ++i) {
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, sizeof(path) - 1, false);
        if (!url) return 1;
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        CFDataRef data = CFURLCreateBookmarkData(NULL, url, 0, NULL, NULL, NULL);
        if (i >= 0) times[i] = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
        CFRelease(url);
        if (!data) return 1;
        Boolean stale = false;
        CFURLRef resolved = CFURLCreateByResolvingBookmarkData(NULL, data,
            kCFURLBookmarkResolutionWithoutUIMask | kCFURLBookmarkResolutionWithoutMountingMask,
            NULL, NULL, &stale, NULL);
        CFRelease(data);
        UInt8 bytes[1024];
        int valid = resolved && !stale && CFURLGetFileSystemRepresentation(resolved, true, bytes, sizeof(bytes)) &&
                    !strcmp(path, (const char *)bytes);
        if (resolved) CFRelease(resolved);
        if (!valid) return 1;
    }
    qsort(times, COUNT, sizeof(times[0]), compare_times);
    printf("CFURL bookmark creation median %.1f us (%d samples)\n", times[COUNT / 2] / 1000.0, COUNT);
    return 0;
}

// A bulk scan describes entries on the enumerated volume. Even for a
// mounted child, crossing into that volume is a separate path lookup.
static int check_bulk_ids(const char *path) {
    struct attrlist request = {
        .bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_DEVID |
                      ATTR_CMN_FSID | ATTR_CMN_OBJTYPE | ATTR_CMN_FILEID,
    };
    struct entry {
        uint32_t size;
        attribute_set_t attrs;
        attrreference_t name;
        dev_t device;
        fsid_t fsid;
        uint32_t type;
        uint64_t ino;
    };
    int fd = open(path, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return 1;
    struct attrlist keys = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_DEVID | ATTR_CMN_FSID};
    struct { uint32_t size; dev_t device; fsid_t fsid; } parent = {0};
    int failed = fgetattrlist(fd, &keys, &parent, sizeof(parent), 0) || !parent.device;
    // ERANGE must not consume the first batch of entries.
    unsigned char small[32];
    if (getattrlistbulk(fd, &request, small, sizeof(small), 0) != -1 || errno != ERANGE) failed = 1;
    int seen = 0, library = 0;
    while (!failed) {
        unsigned char buffer[512];
        int n = getattrlistbulk(fd, &request, buffer, sizeof(buffer), 0);
        if (!n) break;
        if (n < 0 || n > 4096 - seen) { failed = 1; break; }
        seen += n;
        size_t offset = 0;
        for (int i = 0; i < n; ++i) {
            struct entry entry;
            if (sizeof(buffer) - offset < sizeof(entry)) { failed = 1; break; }
            memcpy(&entry, buffer + offset, sizeof(entry));
            if (entry.size > sizeof(buffer) - offset || entry.size <= sizeof(entry) ||
                entry.attrs.commonattr != request.commonattr || entry.device != parent.device ||
                memcmp(&entry.fsid, &parent.fsid, sizeof(entry.fsid)) ||
                entry.name.attr_dataoffset != (int)(sizeof(entry) - offsetof(struct entry, name)) ||
                !entry.name.attr_length || entry.name.attr_length > entry.size - sizeof(entry)) {
                fprintf(stderr, "Invalid bulk attributes on %s, mask %#x\n", path, entry.attrs.commonattr);
                failed = 1;
                break;
            }
            const char *name = (const char *)buffer + offset + sizeof(entry);
            if (name[entry.name.attr_length - 1]) { failed = 1; break; }
            if (!strcmp(path, "/System") && !strcmp(name, "Library")) {
                struct stat st;
                if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) || st.st_ino != entry.ino ||
                    entry.type != 2 || library) { failed = 1; break; }
                library = 1;
            }
            offset += entry.size;
        }
    }
    close(fd);
    return failed || !seen || (!strcmp(path, "/System") && !library);
}

// The host mutates the file or the directory above its mount after each
// reply. The next lookup must see the change without a guest-side write.
static int check_refresh(const char *path) {
    struct stat st;
    for (int step = 0; step < 7; ++step) {
        int rc = stat(path, &st);
        if (step == 2 || step == 4) {
            if (!rc || errno != (step == 2 ? ENOENT : ENOTDIR)) return step + 1;
        } else if (step == 3 || step == 5) {
            if (rc || !S_ISDIR(st.st_mode)) return step + 1;
        } else {
            if (rc || !S_ISREG(st.st_mode) || st.st_size != (step == 0 ? 1 : step == 1 ? 6 : 2)) return step + 1;
        }
        struct attrlist request = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_OBJTYPE};
        struct { uint32_t size, type; } attr;
        rc = getattrlist(path, &request, &attr, sizeof(attr), FSOPT_NOFOLLOW);
        if (step == 2 || step == 4) {
            if (!rc || errno != (step == 2 ? ENOENT : ENOTDIR)) return step + 20;
        } else {
            uint32_t type = step == 6 ? 5 : S_ISDIR(st.st_mode) ? 2 : 1;
            if (rc || attr.size != sizeof(attr) || attr.type != type) return step + 20;
        }
        struct statfs fs;
        rc = statfs(path, &fs);
        if (step == 2 || step == 4) {
            if (!rc || errno != (step == 2 ? ENOENT : ENOTDIR)) return step + 10;
        } else if (rc) return step + 10;
        char ack;
        if (step < 6 && (write(1, "+", 1) != 1 || read(0, &ack, 1) != 1 || ack != '+')) return 8;
    }
    return lstat(path, &st) || !S_ISLNK(st.st_mode);
}

// A single walk must yield each name exactly once, even when a one-shot
// listing overflows and has to start over with a seekable snapshot.
static int check_listing(const char *path, unsigned count) {
    unsigned char seen[640] = {0};
    if (count > sizeof(seen)) return 1;
    DIR *dir = opendir(path);
    if (!dir) return 2;
    unsigned found = 0;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(dir);
        if (!e) {
            if (errno) return 3;
            break;
        }
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char *end;
        unsigned long index = strtoul(e->d_name + 1, &end, 10);
        if (e->d_name[0] != 'n' || strlen(e->d_name) != 6 || *end || index >= count || seen[index]) return 4;
        seen[index] = 1;
        ++found;
    }
    return closedir(dir) || found != count ? 5 : 0;
}

static int check_listing_refresh(const char *path) {
    // nNNNNN occupies 32 bytes in linux_dirent64, plus two dot records.
    const unsigned counts[] = {12, 125, 126, 127, 274, 509, 510, 511, 640, 11};
    const size_t rounds = sizeof(counts) / sizeof(counts[0]);
    for (size_t i = 0; i < rounds; ++i) {
        int error = check_listing(path, counts[i]);
        if (error) return 10 * (int)i + error;
        char ack;
        if (i + 1 < rounds && (write(1, "+", 1) != 1 || read(0, &ack, 1) != 1 || ack != '+')) return 90;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--listing-refresh")) return check_listing_refresh(argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--refresh")) return check_refresh(argv[2]);
    if (argc == 4 && !strcmp(argv[1], "--descendant"))
        return check_descendant(argv[2], argv[3]);
    if (argc == 2 && !strcmp(argv[1], "--bookmark-volume")) return check_bookmark_volume();
    if (argc == 2 && !strcmp(argv[1], "--measure-bookmarks")) return measure_bookmarks();
    if (argc == 2 && !strcmp(argv[1], "--measure-mounts")) return measure_mounts();
    if (argc == 2 && !strcmp(argv[1], "--bulk-ids"))
        return check_bulk_ids("/System") || check_bulk_ids("/System/Volumes");
    if (argc == 2 && !strcmp(argv[1], "--mount-ids")) return check_mount_ids();
    if (argc == 2 && !strcmp(argv[1], "--hidden-volume")) {
        const char *hidden = "/System/Volumes/VM";
        struct stat st;
        struct statfs mounts[32];
        if (stat(hidden, &st) != -1 || errno != ENOENT) return 1;
        int count = getfsstat(mounts, sizeof(mounts), MNT_NOWAIT);
        if (count <= 0 || count != getfsstat(NULL, 0, MNT_NOWAIT)) return 2;
        for (int i = 0; i < count; ++i)
            if (!strcmp(mounts[i].f_mntonname, hidden)) return 3;
        return 0;
    }
    // Give the private directory an explicit guest owner. The two hosts
    // can map an unmarked directory to different default identities.
    if (argc == 2 && !strcmp(argv[1], "--set-owner")) {
        if (chown("/locked", 54321, 54321)) {
            perror("set private directory owner");
            return 1;
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--permissions")) {
        struct stat st;
        if (stat("/public/child", &st) || !S_ISREG(st.st_mode)) return 1;
        struct statfs fs;
        if (statfs("/public/child", &fs) || !statfs("/locked/child", &fs) || errno != EACCES) return 4;
        if (stat("/locked", &st) || st.st_uid != 54321 || (st.st_mode & 0777) != 0700 || geteuid() != 12345) {
            fputs("Unexpected private directory owner, mode or user\n", stderr);
            return 3;
        }
        if (!stat("/locked/child", &st) || errno != EACCES) {
            fputs("Failed to enforce directory search permissions\n", stderr);
            return 2;
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--merged")) {
        int error = check_merged_paths();
        if (error) fprintf(stderr, "Merged path case %d failed\n", error);
        return error;
    }
    if (argc == 2 && check_live_directory(argv[1])) {
        fputs("Stale directory identity or access mode\n", stderr);
        return 14;
    }
    if (argc == 2 && (check_mount_status(argv[1], 0) || check_directory_url(argv[1], "/"))) return 12;
    int link_error = check_file_links();
    if (link_error) {
        fprintf(stderr, "File link attribute case %d failed\n", link_error);
        return 15;
    }
    if (check_path_resolution()) {
        fputs("Incorrect attribute path resolution\n", stderr);
        return 13;
    }
    if (check_directory_inode()) {
        fputs("Directory entry and stat disagree\n", stderr);
        return 11;
    }
    if (check_volume_identity()) return 10;
    if (check_mount_status("/", DIR_MNTSTATUS_MNTPOINT) || check_mount_status("/System", 0)) {
        fputs("Incorrect directory mount status or full-path layout\n", stderr);
        return 7;
    }
    if (check_capabilities() || check_vol_packing_order()) {
        fputs("Missing standalone volume capabilities or wrong ATTR_VOL packing order\n", stderr);
        return 8;
    }
    if (check_directory_fields() || check_directory_url("/", "/")) {
        fputs("Incorrect directory attribute handling or missing root identifier\n", stderr);
        return 9;
    }
    struct attrlist request = {
        .bitmapcount = ATTR_BIT_MAP_COUNT,
        .volattr = ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES | ATTR_VOL_UUID | ATTR_VOL_ATTRIBUTES,
    };
    int fd = open("/", O_RDONLY | O_DIRECTORY);
    if (fd < 0) {
        perror("open /");
        return 1;
    }

    VolumeReply path = {0}, descriptor = {0};
    if (getattrlist("/", &request, &path, sizeof(path), FSOPT_ATTR_CMN_EXTENDED) ||
        fgetattrlist(fd, &request, &descriptor, sizeof(descriptor), 0)) {
        perror("volume attributes");
        close(fd);
        return 2;
    }
    if (path.size != sizeof(path) || descriptor.size != sizeof(descriptor) ||
        memcmp(&path, &descriptor, sizeof(path)) ||
        !(path.capabilities.capabilities[VOL_CAPABILITIES_INTERFACES] & VOL_CAP_INT_ATTRLIST) ||
        !(path.attributes.validattr.volattr & ATTR_VOL_UUID)) {
        fputs("Unexpected volume attribute layout or capabilities\n", stderr);
        close(fd);
        return 3;
    }

    request.volattr = ATTR_VOL_INFO | ATTR_VOL_UUID;
    unsigned char uuid[sizeof(uint32_t) + sizeof(path.uuid)];
    uint32_t full_size = 0;
    if (getattrlist("/", &request, uuid, sizeof(uuid), 0) ||
        fgetattrlist(fd, &request, &full_size, sizeof(full_size), FSOPT_REPORT_FULLSIZE)) {
        perror("volume UUID");
        close(fd);
        return 4;
    }
    if (full_size != sizeof(uuid) || memcmp(uuid + sizeof(uint32_t), path.uuid, sizeof(path.uuid))) {
        fputs("Inconsistent volume UUID or truncated length\n", stderr);
        close(fd);
        return 5;
    }
    return close(fd) ? 6 : 0;
}
