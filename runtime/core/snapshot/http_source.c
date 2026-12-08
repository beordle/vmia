#include "core/snapshot/http_source.h"

#include "core/linux_errno.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int http_source_read(void *context, uint64_t offset, size_t length, void *out) {
    SnapshotHttpSource *src = context;
    if (!src || !src->session || offset > src->size || length > src->size - offset) return -LINUX_EINVAL;
    if (!length) return 0;

    FetchRangeRequest req = {
        .offset = offset,
        .length = length,
        .if_match = src->etag[0] ? src->etag : NULL,
        .allow_http = src->allow_http,
    };
    FetchRangeResult res = {0};
    kernel_mutex_lock(&src->lock);
    int rc = fetch_range_session_read(src->session, &req, out, &res, src->last_error, sizeof(src->last_error));
    kernel_mutex_unlock(&src->lock);
    if (rc != 0) {
        if (res.status == 412) return -LINUX_ESTALE;
        return -LINUX_EIO;
    }
    if (res.total_size && res.total_size != src->size) return -LINUX_ESTALE;
    return 0;
}

int snapshot_source_http_init(SnapshotSource *source, SnapshotHttpSource *backing,
                              const FetchSettings *settings, const char *url, int allow_http) {
    if (!source || !backing || !url || !*url) return -LINUX_EINVAL;
    memset(backing, 0, sizeof(*backing));
    if (settings) backing->settings = *settings;
    backing->allow_http = allow_http ? 1 : 0;
    size_t ulen = strlen(url);
    backing->url = malloc(ulen + 1);
    if (!backing->url) return -LINUX_ENOMEM;
    memcpy(backing->url, url, ulen + 1);
    kernel_mutex_init(&backing->lock);

    backing->session = fetch_range_session_new(&backing->settings, backing->url, backing->allow_http,
                                               backing->last_error, sizeof(backing->last_error));
    if (!backing->session) {
        kernel_mutex_destroy(&backing->lock);
        free(backing->url);
        backing->url = NULL;
        return -LINUX_EIO;
    }

    unsigned char probe = 0;
    FetchRangeRequest req = {
        .offset = 0,
        .length = 1,
        .if_match = NULL,
        .allow_http = backing->allow_http,
    };
    FetchRangeResult res = {0};
    if (fetch_range_session_read(backing->session, &req, &probe, &res,
                                 backing->last_error, sizeof(backing->last_error)) != 0) {
        snapshot_source_http_destroy(backing);
        return -LINUX_EIO;
    }
    if (!res.total_size) {
        snprintf(backing->last_error, sizeof(backing->last_error), "server did not report total size in Content-Range");
        snapshot_source_http_destroy(backing);
        return -LINUX_ENOTSUP;
    }
    backing->size = res.total_size;
    snprintf(backing->etag, sizeof(backing->etag), "%s", res.etag);

    source->size = backing->size;
    source->read = http_source_read;
    source->context = backing;
    return 0;
}

void snapshot_source_http_destroy(SnapshotHttpSource *backing) {
    if (!backing) return;
    fetch_range_session_free(backing->session);
    backing->session = NULL;
    kernel_mutex_destroy(&backing->lock);
    free(backing->url);
    backing->url = NULL;
}
