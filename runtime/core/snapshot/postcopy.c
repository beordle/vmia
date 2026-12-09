#include "core/snapshot/postcopy.h"

#include "core/linux_errno.h"
#include "core/snapshot/snapshot.h"

#include <stdlib.h>
#include <string.h>

static const unsigned char POSTCOPY_MAGIC[8] = {'V', 'M', 'I', 'A', 'P', 'C', '0', '1'};

static void put_le64(unsigned char out[8], uint64_t v) {
    for (int i = 0; i < 8; ++i) out[i] = (unsigned char)(v >> (i * 8));
}

static uint64_t get_le64(const unsigned char in[8]) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= (uint64_t)in[i] << (i * 8);
    return v;
}

int snapshot_postcopy_serve(const SnapshotPostCopyTransport *transport,
                            const unsigned char *snapshot, size_t size, size_t head_bytes) {
    if (!transport || !transport->read_exact || !transport->write_exact || (!snapshot && size))
        return -LINUX_EINVAL;
    if (!head_bytes) head_bytes = SNAPSHOT_POSTCOPY_DEFAULT_HEAD;
    if (head_bytes > size) head_bytes = size;

    unsigned char hdr[24];
    memcpy(hdr, POSTCOPY_MAGIC, 8);
    put_le64(hdr + 8, (uint64_t)size);
    put_le64(hdr + 16, (uint64_t)head_bytes);
    int err = transport->write_exact(transport->ctx, hdr, sizeof(hdr));
    if (!err && head_bytes) err = transport->write_exact(transport->ctx, snapshot, head_bytes);
    if (err) return err;

    for (;;) {
        unsigned char op = 0;
        err = transport->read_exact(transport->ctx, &op, 1);
        if (err) {
            // Peer closed after finishing or exiting; treat EOF cleanly.
            return 0;
        }
        if (op == SNAPSHOT_POSTCOPY_OP_DONE) {
            unsigned char ok = 0;
            (void)transport->write_exact(transport->ctx, &ok, 1);
            return 0;
        }
        if (op != SNAPSHOT_POSTCOPY_OP_FETCH) return -LINUX_EINVAL;

        unsigned char req[16];
        err = transport->read_exact(transport->ctx, req, sizeof(req));
        if (err) return err;
        uint64_t offset = get_le64(req);
        uint64_t length = get_le64(req + 8);

        unsigned char rep[9];
        if (offset > size || length > size - offset) {
            rep[0] = (unsigned char)LINUX_EINVAL;
            put_le64(rep + 1, 0);
            err = transport->write_exact(transport->ctx, rep, sizeof(rep));
            if (err) return err;
            continue;
        }
        rep[0] = 0;
        put_le64(rep + 1, length);
        err = transport->write_exact(transport->ctx, rep, sizeof(rep));
        if (!err && length) err = transport->write_exact(transport->ctx, snapshot + offset, (size_t)length);
        if (err) return err;
    }
}

static int postcopy_source_read(void *ctx, uint64_t offset, size_t length, void *out) {
    SnapshotPostCopySource *pc = ctx;
    if (!pc || offset > pc->total_size || length > pc->total_size - offset) return -LINUX_EINVAL;
    if (!length) return 0;

    // Fast path: served from eager head buffer (0 RTT).
    if (pc->head && offset <= pc->head_size && length <= pc->head_size - offset) {
        memcpy(out, pc->head + offset, length);
        return 0;
    }

    kernel_mutex_lock(&pc->lock);
    if (pc->finished || !pc->transport.write_exact || !pc->transport.read_exact) {
        kernel_mutex_unlock(&pc->lock);
        return -LINUX_EIO;
    }
    unsigned char req[17];
    req[0] = SNAPSHOT_POSTCOPY_OP_FETCH;
    put_le64(req + 1, offset);
    put_le64(req + 9, (uint64_t)length);
    int err = pc->transport.write_exact(pc->transport.ctx, req, sizeof(req));
    unsigned char rep[9] = {0};
    if (!err) err = pc->transport.read_exact(pc->transport.ctx, rep, sizeof(rep));
    if (!err) {
        if (rep[0] != 0) {
            err = -(int)rep[0];
        } else {
            uint64_t actual = get_le64(rep + 1);
            if (actual != (uint64_t)length) err = -LINUX_EIO;
            else err = pc->transport.read_exact(pc->transport.ctx, out, length);
        }
    }
    if (!err) {
        pc->fetch_ops++;
        pc->fetch_bytes += length;
    }
    kernel_mutex_unlock(&pc->lock);
    return err;
}

int snapshot_postcopy_client_init(SnapshotSource *out_source, SnapshotPostCopySource *backing,
                                  SnapshotPostCopyTransport transport) {
    if (!out_source || !backing || !transport.read_exact || !transport.write_exact) return -LINUX_EINVAL;
    memset(backing, 0, sizeof(*backing));
    backing->transport = transport;
    kernel_mutex_init(&backing->lock);

    unsigned char hdr[24];
    int err = transport.read_exact(transport.ctx, hdr, sizeof(hdr));
    if (err || memcmp(hdr, POSTCOPY_MAGIC, 8) != 0) {
        kernel_mutex_destroy(&backing->lock);
        return err ? err : -LINUX_EINVAL;
    }
    uint64_t total_size = get_le64(hdr + 8);
    uint64_t head_size = get_le64(hdr + 16);
    if (head_size > total_size || head_size > (UINT64_C(64) << 20)) {
        kernel_mutex_destroy(&backing->lock);
        return -LINUX_EINVAL;
    }
    if (head_size) {
        backing->head = malloc((size_t)head_size);
        if (!backing->head) {
            kernel_mutex_destroy(&backing->lock);
            return -LINUX_ENOMEM;
        }
        err = transport.read_exact(transport.ctx, backing->head, (size_t)head_size);
        if (err) {
            free(backing->head);
            backing->head = NULL;
            kernel_mutex_destroy(&backing->lock);
            return err;
        }
        backing->head_size = (size_t)head_size;
    }
    backing->total_size = total_size;

    out_source->size = total_size;
    out_source->read = postcopy_source_read;
    out_source->context = backing;
    return 0;
}

void snapshot_postcopy_client_finish(SnapshotPostCopySource *backing) {
    if (!backing) return;
    kernel_mutex_lock(&backing->lock);
    if (!backing->finished && backing->transport.write_exact) {
        unsigned char op = SNAPSHOT_POSTCOPY_OP_DONE;
        unsigned char ack = 0;
        if (!backing->transport.write_exact(backing->transport.ctx, &op, 1) && backing->transport.read_exact)
            (void)backing->transport.read_exact(backing->transport.ctx, &ack, 1);
    }
    backing->finished = 1;
    if (backing->transport.close) backing->transport.close(backing->transport.ctx);
    backing->transport.close = NULL;
    kernel_mutex_unlock(&backing->lock);
}

void snapshot_postcopy_on_drained(void *context) {
    snapshot_postcopy_client_finish((SnapshotPostCopySource *)context);
}

void snapshot_postcopy_client_destroy(SnapshotPostCopySource *backing) {
    if (!backing) return;
    snapshot_postcopy_client_finish(backing);
    free(backing->head);
    backing->head = NULL;
    backing->head_size = 0;
    kernel_mutex_destroy(&backing->lock);
}

int snapshot_postcopy_parse_tcp(const char *url, char *host, size_t host_cap, uint16_t *port) {
    if (!url || !host || !host_cap || !port) return -LINUX_EINVAL;
    const char *p = url;
    if (!strncmp(p, "tcp://", 6)) p += 6;
    const char *colon = strrchr(p, ':');
    if (!colon || colon == p || !colon[1]) return -LINUX_EINVAL;
    size_t hlen = (size_t)(colon - p);
    if (hlen >= host_cap) return -LINUX_EINVAL;
    memcpy(host, p, hlen);
    host[hlen] = 0;
    char *end = NULL;
    unsigned long v = strtoul(colon + 1, &end, 10);
    if (!end || *end || v == 0 || v > 65535) return -LINUX_EINVAL;
    *port = (uint16_t)v;
    return 0;
}

unsigned snapshot_postcopy_expected_members(const unsigned char *snapshot, size_t size) {
    unsigned expected = 1;
    SnapshotSession *sess = calloc(1, sizeof(*sess));
    if (sess) {
        if (snapshot_session_read(snapshot, size, sess) == 1 && sess->members > 1)
            expected = sess->members;
        free(sess);
    }
    return expected;
}

int snapshot_postcopy_server_done(unsigned expected_members, int served, int active, int idle_ms) {
    if (served <= 0 || active > 0) return 0;
    if (served >= (int)expected_members) {
        int grace = served > (int)expected_members ? 250 : 1000;
        return idle_ms >= grace;
    }
    // Single-connection multi-process targets (e.g. Wasm restoring all session members over 1
    // connection) send OP_DONE on that 1 connection; exit once no further peer connects in 1500ms.
    return idle_ms >= 1500;
}
