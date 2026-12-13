#include "vp_store.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/file.h>
#include <sys/xattr.h>
#include <unistd.h>

static const char platform_attr[] = "org.vmia.darwin.platform-uuid";
static const char *const slots[DARWIN_VP_DOMAIN_COUNT] = {
    [DARWIN_VP_KEYSTORE] = "org.vmia.darwin.vp-keystore",
    [DARWIN_VP_CREDENTIAL_MANAGER] = "org.vmia.darwin.vp-credential-manager",
};

// Version 1 on little-endian Darwin. One attribute replacement publishes the
// whole record. Framing detects mismatches, not tampering or rollback.
typedef struct {
    uint8_t magic[4];
    uint32_t domain;
    uuid_t platform;
    uint64_t revision;
    uint32_t size, reserved;
    uint8_t sealed[DARWIN_VP_MAX_SEALED];
} VPRecord;
enum { HEADER = offsetof(VPRecord, sealed) };
_Static_assert(HEADER == 40 && sizeof(VPRecord) == HEADER + DARWIN_VP_MAX_SEALED, "VP record layout");

static int valid_uuid(const uuid_t id) {
    return (id[6] >> 4) == 4 && (id[8] & 0xc0) == 0x80;
}

static int read_record(const DarwinVPStore *store, enum DarwinVPDomain domain, VPRecord *record) {
    uuid_t current;
    ssize_t n = fgetxattr(store->upper, platform_attr, current, sizeof(current), 0, 0);
    if (n < 0) return errno;
    if (n != sizeof(current) || uuid_compare(current, store->platform)) return EINVAL;
    n = fgetxattr(store->upper, slots[domain], record, sizeof(*record), 0, 0);
    if (n < 0 && errno == ENOATTR) {
        memset(record, 0, HEADER);
        memcpy(record->magic, "VPS1", 4);
        record->domain = domain;
        uuid_copy(record->platform, store->platform);
        return 0;
    }
    if (n < 0) return errno;
    if (n < HEADER || (size_t)n > sizeof(*record) || memcmp(record->magic, "VPS1", 4) || record->domain != (uint32_t)domain ||
        uuid_compare(record->platform, store->platform) || !record->revision ||
        record->reserved || record->size != (size_t)n - HEADER) return EINVAL;
    return 0;
}

int darwin_vp_store_init(DarwinVPStore *store, int upper, const uuid_t candidate) {
    if (!store || upper < 0 || !candidate || !valid_uuid(candidate)) return EINVAL;
    DarwinVPStore opened = {.upper = upper};
    ssize_t n = fgetxattr(upper, platform_attr, opened.platform, sizeof(uuid_t), 0, 0);
    if (n < 0 && errno == ENOATTR) {
        // A copy missing only its identity must not silently adopt orphan records.
        for (unsigned i = 0; i < DARWIN_VP_DOMAIN_COUNT; ++i) {
            if (fgetxattr(upper, slots[i], NULL, 0, 0, 0) >= 0) return EINVAL;
            if (errno != ENOATTR) return errno;
        }
        if (fsetxattr(upper, platform_attr, candidate, sizeof(uuid_t), 0, XATTR_CREATE) && errno != EEXIST)
            return errno;
        n = fgetxattr(upper, platform_attr, opened.platform, sizeof(uuid_t), 0, 0);
    }
    if (n < 0) return errno;
    if (n != sizeof(uuid_t) || !valid_uuid(opened.platform)) return EINVAL;
    for (unsigned i = 0; i < DARWIN_VP_DOMAIN_COUNT; ++i) {
        VPRecord record;
        int error = read_record(&opened, i, &record);
        if (error) return error;
    }
    *store = opened;
    return 0;
}

int darwin_vp_store_read(const DarwinVPStore *store, enum DarwinVPDomain domain,
                         uint64_t *revision, void *sealed, size_t *size) {
    if (!store || (unsigned)domain >= DARWIN_VP_DOMAIN_COUNT || !revision || !size) return EINVAL;
    VPRecord record;
    int error = read_record(store, domain, &record);
    if (error) return error;
    size_t capacity = *size;
    *size = record.size;
    if (record.size > capacity || (record.size && !sealed)) return ERANGE;
    if (record.size) memcpy(sealed, record.sealed, record.size);
    *revision = record.revision;
    return 0;
}

int darwin_vp_store_commit(const DarwinVPStore *store, enum DarwinVPDomain domain,
                           uint64_t expected, const void *sealed, size_t size) {
    if (!store || (unsigned)domain >= DARWIN_VP_DOMAIN_COUNT || size > DARWIN_VP_MAX_SEALED ||
        (size && !sealed)) return EINVAL;
    // A fresh open description also excludes competing writers that inherited
    // the same upper descriptor. Never resolve a guest-supplied path.
    int fd = openat(store->upper, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return errno;
    VPRecord record;
    int error = flock(fd, LOCK_EX) ? errno : read_record(store, domain, &record);
    if (!error && record.revision != expected) error = EAGAIN;
    if (!error && expected == UINT64_MAX) error = EOVERFLOW;
    if (!error) {
        record.revision = expected + 1;
        record.size = (uint32_t)size;
        if (size) memcpy(record.sealed, sealed, size);
        if (fsetxattr(fd, slots[domain], &record, HEADER + size, 0, expected ? XATTR_REPLACE : XATTR_CREATE))
            error = errno;
    }
    close(fd);
    return error;
}
