#include "vp_store.h"

#include <mbedtls/chachapoly.h>
#include <mbedtls/platform_util.h>
#include <errno.h>
#include <stdlib.h>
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

// Little-endian Darwin. Version 2 appends a nonce and authentication tag
// after the ciphertext. The unchanged 40-byte header is associated data.
typedef struct {
    uint8_t magic[4];
    uint32_t domain;
    uuid_t platform;
    uint64_t revision;
    uint32_t size, reserved;
    uint8_t sealed[DARWIN_VP_MAX_SEALED + 12 + 16];
} VPRecord;
enum { HEADER = offsetof(VPRecord, sealed), NONCE = 12, TAG = 16, OVERHEAD = NONCE + TAG };
_Static_assert(HEADER == 40 && sizeof(VPRecord) >= HEADER + DARWIN_VP_MAX_SEALED + OVERHEAD, "VP record layout");

static int valid_uuid(const uuid_t id) {
    return (id[6] >> 4) == 4 && (id[8] & 0xc0) == 0x80;
}

static int protect(const DarwinVPStore *store, VPRecord *record, int encrypt) {
    unsigned char *nonce = record->sealed + record->size;
    unsigned char *tag = nonce + NONCE;
    unsigned char scratch[DARWIN_VP_MAX_SEALED];
    const unsigned char *aad = (const unsigned char *)record;
    mbedtls_chachapoly_context context;
    mbedtls_chachapoly_init(&context);
    int status = mbedtls_chachapoly_setkey(&context, store->key);
    if (!status && encrypt) {
        arc4random_buf(nonce, NONCE);
        status = mbedtls_chachapoly_encrypt_and_tag(&context, record->size, nonce, aad, HEADER,
                                                    record->sealed, scratch, tag);
    } else if (!status) {
        status = mbedtls_chachapoly_auth_decrypt(&context, record->size, nonce, aad, HEADER,
                                                 tag, record->sealed, scratch);
    }
    mbedtls_chachapoly_free(&context);
    if (!status) memcpy(record->sealed, scratch, record->size);
    mbedtls_platform_zeroize(scratch, record->size);
    return status ? (encrypt ? EIO : EACCES) : 0;
}

static int read_record(const DarwinVPStore *store, enum DarwinVPDomain domain, VPRecord *record) {
    uuid_t current;
    ssize_t n = fgetxattr(store->upper, platform_attr, current, sizeof(current), 0, 0);
    if (n < 0) return errno;
    if (n != sizeof(current) || uuid_compare(current, store->platform)) return EINVAL;
    n = fgetxattr(store->upper, slots[domain], record, sizeof(*record), 0, 0);
    if (n < 0 && errno == ENOATTR) {
        memset(record, 0, HEADER);
        memcpy(record->magic, store->keyed ? "VPS2" : "VPS1", 4);
        record->domain = domain;
        uuid_copy(record->platform, store->platform);
        return 0;
    }
    if (n < 0) return errno;
    if (n < HEADER || (size_t)n > sizeof(*record)) return EINVAL;
    if (memcmp(record->magic, store->keyed ? "VPS2" : "VPS1", 4))
        return !memcmp(record->magic, store->keyed ? "VPS1" : "VPS2", 4) ? EACCES : EINVAL;
    if (record->domain != (uint32_t)domain || uuid_compare(record->platform, store->platform) ||
        !record->revision || record->reserved || record->size > DARWIN_VP_MAX_SEALED ||
        (size_t)n != HEADER + record->size + (store->keyed ? OVERHEAD : 0)) return EINVAL;
    return store->keyed ? protect(store, record, 0) : 0;
}

void darwin_vp_store_close(DarwinVPStore *store) {
    mbedtls_platform_zeroize(store, sizeof(*store));
    store->upper = -1;
}

int darwin_vp_store_init(DarwinVPStore *store, int upper, const uuid_t candidate) {
    return darwin_vp_store_open(store, upper, candidate, NULL);
}

int darwin_vp_store_open(DarwinVPStore *store, int upper, const uuid_t candidate,
                         const uint8_t key[DARWIN_VP_KEY_SIZE]) {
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
    if (key) {
        memcpy(opened.key, key, sizeof(opened.key));
        opened.keyed = 1;
    }
    for (unsigned i = 0; i < DARWIN_VP_DOMAIN_COUNT; ++i) {
        VPRecord record;
        int error = read_record(&opened, i, &record);
        mbedtls_platform_zeroize(&record, sizeof(record));
        if (error) {
            darwin_vp_store_close(&opened);
            return error;
        }
    }
    *store = opened;
    darwin_vp_store_close(&opened);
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
    if (record.size > capacity || (record.size && !sealed)) error = ERANGE;
    else {
        if (record.size) memcpy(sealed, record.sealed, record.size);
        *revision = record.revision;
    }
    mbedtls_platform_zeroize(&record, sizeof(record));
    return error;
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
        if (store->keyed) error = protect(store, &record, 1);
        size_t bytes = HEADER + size + (store->keyed ? OVERHEAD : 0);
        if (!error && fsetxattr(fd, slots[domain], &record, bytes, 0, expected ? XATTR_REPLACE : XATTR_CREATE))
            error = errno;
    }
    mbedtls_platform_zeroize(&record, sizeof(record));
    close(fd);
    return error;
}
