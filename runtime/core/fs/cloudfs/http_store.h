#ifndef ELF_RUNTIME_CORE_FS_CLOUDFS_HTTP_STORE_H
#define ELF_RUNTIME_CORE_FS_CLOUDFS_HTTP_STORE_H

// The metadata engine and the object store of cloudfs (core/fs/cloudfs/backend.h) at servers
// (refactor/63-cloudfs.md, section 8): a proxy that speaks cloudfs's own small protocol, whatever engine is
// behind it, and any server that speaks S3's.
//
// One request at a time over both: the caller's to see to. -LINUX_EAGAIN: no answer came, or one that says the
// server cannot now; the same request may well succeed in a moment.

#include "core/fetch/session.h"
#include "core/fs/cloudfs/backend.h"

enum {
    CLOUDFS_KEY_MAX = 256,
    CLOUDFS_TOKEN_MAX = 4096,
    CLOUDFS_WHY_MAX = 512,
};

typedef struct {
    char access_key[CLOUDFS_KEY_MAX], secret_key[CLOUDFS_KEY_MAX];
    char session_token[CLOUDFS_TOKEN_MAX];  // of temporary keys, or ""
    char metadata_token[CLOUDFS_TOKEN_MAX]; // for the metadata proxy, or ""
} CloudfsCredentials;

typedef struct {
    // Asked before every request, so that keys may be replaced while an instance runs. 0 or a negative errno.
    int (*credentials)(void *context, CloudfsCredentials *out);
    void *context;
    const char *region; // for the signature
    const char *prefix; // of every object's name, without '/' at either end; or ""

    FetchSession *metadata, *objects;
    char why[CLOUDFS_WHY_MAX]; // the last request failed, for a message; "" when it did not
} CloudfsHttpStore;

// Fills in what `store` has not: its sessions with the proxy at `metadata_url` and the bucket at `objects_url`
// (as a URL names it: https://BUCKET.HOST or https://HOST/BUCKET). 0, or -1 with why in store->why.
int cloudfs_http_store_open(CloudfsHttpStore *store, FetchClient *client, const char *metadata_url, const char *objects_url);
void cloudfs_http_store_close(CloudfsHttpStore *store);
// Closes the connections, which the next requests make again.
void cloudfs_http_store_rest(const CloudfsHttpStore *store);

CloudfsMetadata cloudfs_http_metadata(CloudfsHttpStore *store);
CloudfsObjects cloudfs_s3_objects(CloudfsHttpStore *store);

// Whether `text` can be part of a session's id, a prefix or a bucket's path: letters, digits, '-', '_', '.',
// and '/' where `slashes`. What S3's signature and a URL write the same way.
int cloudfs_plain_name(const char *text, int slashes);

#endif
