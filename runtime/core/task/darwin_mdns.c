#include "core/task/darwin_mdns.h"
#include "core/fd/fd_table.h"
#include "core/fd/files.h"
#include "core/linux_errno.h"
#include "core/mm/mm.h"
#include "core/net/dns_wire.h"
#include "core/net/socket.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum {
    MDNS_IPC_VERSION = 1,
    MDNS_HDR_LEN = 28,
    MDNS_OP_CONNECTION = 1,
    MDNS_OP_QUERY = 8,
    MDNS_OP_ADDRINFO = 16,
    MDNS_OP_CANCEL = 63,
    MDNS_REPLY_QUERY = 68,
    MDNS_REPLY_ADDRINFO = 72,
    MDNS_FLAG_MORE_COMING = 1,
    MDNS_FLAG_ADD = 2,
    MDNS_ERR_NO_SUCH_RECORD = -65554,
    MDNS_BUF_CAP = 8192,
};

typedef struct {
    KernelProcess *process;
    unsigned open_flags;
    uint16_t dns_id;
    uint8_t in_buf[MDNS_BUF_CAP];
    size_t in_len;
    uint8_t out_buf[MDNS_BUF_CAP];
    size_t out_pos, out_len;
} DarwinMdnsConn;

static uint32_t get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint16_t get_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void out_append(DarwinMdnsConn *conn, const void *data, size_t len) {
    if (!len) return;
    if (conn->out_pos && conn->out_pos == conn->out_len)
        conn->out_pos = conn->out_len = 0;
    if (conn->out_len + len > sizeof(conn->out_buf) && conn->out_pos > 0) {
        size_t rem = conn->out_len - conn->out_pos;
        memmove(conn->out_buf, conn->out_buf + conn->out_pos, rem);
        conn->out_pos = 0;
        conn->out_len = rem;
    }
    if (conn->out_len + len > sizeof(conn->out_buf)) return;
    memcpy(conn->out_buf + conn->out_len, data, len);
    conn->out_len += len;
}

static int parse_ipv4(const char *s, uint8_t out[4]) {
    unsigned parts[4] = {0};
    int idx = 0;
    const char *p = s;
    while (*p == ' ' || *p == '\t') ++p;
    for (int i = 0; i < 4; ++i) {
        if (*p < '0' || *p > '9') return -1;
        unsigned val = 0;
        while (*p >= '0' && *p <= '9') {
            val = val * 10 + (unsigned)(*p - '0');
            if (val > 255) return -1;
            ++p;
        }
        parts[idx++] = val;
        if (i < 3) {
            if (*p != '.') return -1;
            ++p;
        }
    }
    if (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && *p != '#') return -1;
    for (int i = 0; i < 4; ++i) out[i] = (uint8_t)parts[i];
    return 0;
}

static size_t read_nameservers(KernelProcess *process, uint8_t servers[][4], size_t max_servers) {
    size_t count = 0;
    if (process && process->files) {
        KernelPath path;
        if (!kernel_path_resolve(process->files, KERNEL_AT_FDCWD, "/etc/resolv.conf", KERNEL_PATH_FOLLOW, &path) &&
            path.mount && path.mount->ops && path.mount->ops->open) {
            KernelOpened opened = {0};
            if (!path.mount->ops->open(path.mount->fs, path.node, path.rest, 0 /* O_RDONLY */, 0, NULL, &opened)) {
                GuestFdResource res = opened.resource;
                char text[2048];
                int64_t n = -1;
                if (res.ops && res.ops->pread)
                    n = res.ops->pread(res.metadata, text, sizeof(text) - 1, 0);
                else if (res.ops && res.ops->read)
                    n = res.ops->read(res.metadata, text, sizeof(text) - 1, 0);
                if (n > 0) {
                        text[n] = '\0';
                        const char *line = text;
                        while (*line && count < max_servers) {
                            const char *eol = strchr(line, '\n');
                            size_t len = eol ? (size_t)(eol - line) : strlen(line);
                            const char *p = line;
                            while (len && (*p == ' ' || *p == '\t')) { ++p; --len; }
                            if (len > 10 && !memcmp(p, "nameserver", 10) && (p[10] == ' ' || p[10] == '\t')) {
                                char tmp[64];
                                size_t clen = len - 10;
                                if (clen >= sizeof(tmp)) clen = sizeof(tmp) - 1;
                                memcpy(tmp, p + 10, clen);
                                tmp[clen] = '\0';
                                if (!parse_ipv4(tmp, servers[count])) ++count;
                            }
                            if (!eol) break;
                            line = eol + 1;
                        }
                    }
                guest_resource_close(res);
            }
        }
    }
    if (!count && max_servers >= 1) {
        servers[0][0] = 1; servers[0][1] = 1; servers[0][2] = 1; servers[0][3] = 1;
        count = 1;
    }
    return count;
}

static size_t build_dns_query(uint16_t id, const char *name, uint16_t qtype, uint8_t *out, size_t cap) {
    if (cap < 18) return 0;
    memset(out, 0, 12);
    put_be16(out + 0, id);
    put_be16(out + 2, 0x0100); // standard query, RD=1
    put_be16(out + 4, 1);      // QDCOUNT=1
    size_t pos = 12;
    const char *p = name;
    while (*p) {
        if (*p == '.') { ++p; continue; }
        const char *dot = strchr(p, '.');
        size_t llen = dot ? (size_t)(dot - p) : strlen(p);
        if (!llen || llen > 63 || pos + 1 + llen + 5 > cap) return 0;
        out[pos++] = (uint8_t)llen;
        memcpy(out + pos, p, llen);
        pos += llen;
        p += llen;
        if (*p == '.') ++p;
    }
    out[pos++] = 0;
    put_be16(out + pos, qtype); pos += 2;
    put_be16(out + pos, KERNEL_DNS_IN); pos += 2;
    return pos;
}

typedef DarwinDnsRecord MdnsRecord;

static size_t resolve_dns_with_id(KernelProcess *process, uint16_t id, const char *name,
                                  uint16_t qtype, MdnsRecord *records, size_t max_records) {
    if (!name || !*name) return 0;
    // Strip trailing dot for comparisons.
    char clean[256];
    size_t nlen = strlen(name);
    if (nlen >= sizeof(clean)) nlen = sizeof(clean) - 1;
    memcpy(clean, name, nlen);
    clean[nlen] = '\0';
    while (nlen > 0 && clean[nlen - 1] == '.') clean[--nlen] = '\0';
    if (!nlen) return 0;

    // Fast-path localhost and literal IPv4.
    if (!strcmp(clean, "localhost") || !strcmp(clean, "localhost.localdomain")) {
        if (qtype == KERNEL_DNS_A && max_records >= 1) {
            records[0] = (MdnsRecord){.type = KERNEL_DNS_A, .rdlen = 4, .ttl = 300, .rdata = {127, 0, 0, 1}};
            return 1;
        }
        if (qtype == KERNEL_DNS_AAAA && max_records >= 1) {
            records[0] = (MdnsRecord){.type = KERNEL_DNS_AAAA, .rdlen = 16, .ttl = 300, .rdata = {[15] = 1}};
            return 1;
        }
        return 0;
    }
    uint8_t lit4[4];
    if (qtype == KERNEL_DNS_A && !parse_ipv4(clean, lit4) && max_records >= 1) {
        records[0] = (MdnsRecord){.type = KERNEL_DNS_A, .rdlen = 4, .ttl = 300};
        memcpy(records[0].rdata, lit4, 4);
        return 1;
    }

    uint8_t servers[3][4];
    size_t scount = read_nameservers(process, servers, 3);
    assert(scount <= 3); // read_nameservers fills at most max_servers
    uint8_t qbuf[512], rbuf[1024];
    size_t qlen = build_dns_query(id, clean, qtype, qbuf, sizeof(qbuf));
    if (!qlen) return 0;

    int64_t rlen = -1;
    for (size_t s = 0; s < scount; ++s) {
        rlen = guest_socket_dns_exchange(process ? process->sockets : NULL,
                                         servers[s], qbuf, qlen, rbuf, sizeof(rbuf));
        if (rlen >= 12) break;
    }
    if (rlen < 12) return 0;
    if (get_be16(rbuf) != id) return 0;
    uint16_t qdcount = get_be16(rbuf + 4);
    uint16_t ancount = get_be16(rbuf + 6);
    size_t off = 12;
    char tmp_name[KERNEL_DNS_TEXT_MAX + 1];
    for (uint16_t i = 0; i < qdcount; ++i) {
        if (kernel_dns_read_name(rbuf, (size_t)rlen, &off, tmp_name) || off + 4 > (size_t)rlen) return 0;
        off += 4;
    }
    size_t count = 0;
    for (uint16_t i = 0; i < ancount && count < max_records; ++i) {
        if (kernel_dns_read_name(rbuf, (size_t)rlen, &off, tmp_name) || off + 10 > (size_t)rlen) break;
        uint16_t rtype = get_be16(rbuf + off);
        uint16_t rclass = get_be16(rbuf + off + 2);
        uint32_t ttl = get_be32(rbuf + off + 4);
        uint16_t rdlen = get_be16(rbuf + off + 8);
        off += 10;
        if (off + rdlen > (size_t)rlen) break;
        if (rclass == KERNEL_DNS_IN && rtype == qtype &&
            ((qtype == KERNEL_DNS_A && rdlen == 4) || (qtype == KERNEL_DNS_AAAA && rdlen == 16))) {
            records[count].type = rtype;
            records[count].rdlen = rdlen;
            records[count].ttl = ttl ? ttl : 60;
            memcpy(records[count].rdata, rbuf + off, rdlen);
            ++count;
        }
        off += rdlen;
    }
    return count;
}

static size_t resolve_dns(DarwinMdnsConn *conn, const char *name, uint16_t qtype,
                          MdnsRecord *records, size_t max_records) {
    return resolve_dns_with_id(conn->process, ++conn->dns_id, name, qtype, records, max_records);
}

size_t darwin_mdns_resolve(KernelProcess *process, const char *name, uint16_t qtype,
                           DarwinDnsRecord *records, size_t max_records) {
    uint32_t h = 2166136261u ^ qtype;
    if (name) {
        for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
            h ^= *p;
            h *= 16777619u;
        }
    }
    uint16_t id = (uint16_t)((h ^ (h >> 16)) | 1u);
    return resolve_dns_with_id(process, id, name, qtype, records, max_records);
}

static void emit_query_reply(DarwinMdnsConn *conn, const uint8_t ctx_reg[12], const char *fullname,
                             uint32_t flags, int32_t err, uint16_t rrtype, uint16_t rrclass,
                             const uint8_t *rdata, uint16_t rdlen, uint32_t ttl) {
    char dotted[260];
    size_t nlen = strlen(fullname);
    if (nlen >= sizeof(dotted) - 2) nlen = sizeof(dotted) - 2;
    memcpy(dotted, fullname, nlen);
    if (nlen && dotted[nlen - 1] != '.') dotted[nlen++] = '.';
    dotted[nlen++] = '\0';

    uint8_t msg[384];
    size_t pos = MDNS_HDR_LEN;
    put_be32(msg + pos, flags); pos += 4;
    put_be32(msg + pos, 0); pos += 4; // interfaceIndex
    put_be32(msg + pos, (uint32_t)err); pos += 4;
    memcpy(msg + pos, dotted, nlen); pos += nlen;
    put_be16(msg + pos, rrtype); pos += 2;
    put_be16(msg + pos, rrclass); pos += 2;
    put_be16(msg + pos, rdlen); pos += 2;
    if (rdlen && rdata) { memcpy(msg + pos, rdata, rdlen); pos += rdlen; }
    put_be32(msg + pos, ttl); pos += 4;

    put_be32(msg + 0, MDNS_IPC_VERSION);
    put_be32(msg + 4, (uint32_t)(pos - MDNS_HDR_LEN));
    put_be32(msg + 8, 0);
    put_be32(msg + 12, MDNS_REPLY_QUERY);
    memcpy(msg + 16, ctx_reg, 12);
    out_append(conn, msg, pos);
}

static void emit_addrinfo_reply(DarwinMdnsConn *conn, const uint8_t ctx_reg[12], const char *hostname,
                                uint32_t flags, int32_t err, uint16_t qtype,
                                const uint8_t *rdata, uint32_t ttl) {
    char dotted[260];
    size_t nlen = strlen(hostname);
    if (nlen >= sizeof(dotted) - 2) nlen = sizeof(dotted) - 2;
    memcpy(dotted, hostname, nlen);
    if (nlen && dotted[nlen - 1] != '.') dotted[nlen++] = '.';
    dotted[nlen++] = '\0';

    uint8_t msg[384];
    size_t pos = MDNS_HDR_LEN;
    put_be32(msg + pos, flags); pos += 4;
    put_be32(msg + pos, 0); pos += 4; // interfaceIndex
    put_be32(msg + pos, (uint32_t)err); pos += 4;
    memcpy(msg + pos, dotted, nlen); pos += nlen;
    put_be16(msg + pos, qtype); pos += 2;
    put_be16(msg + pos, KERNEL_DNS_IN); pos += 2;
    uint16_t rdlen = !err && rdata ? (qtype == KERNEL_DNS_AAAA ? 16 : 4) : 0;
    put_be16(msg + pos, rdlen); pos += 2;
    if (rdlen) { memcpy(msg + pos, rdata, rdlen); pos += rdlen; }
    put_be32(msg + pos, ttl); pos += 4;

    put_be32(msg + 0, MDNS_IPC_VERSION);
    put_be32(msg + 4, (uint32_t)(pos - MDNS_HDR_LEN));
    put_be32(msg + 8, 0);
    put_be32(msg + 12, MDNS_REPLY_ADDRINFO);
    memcpy(msg + 16, ctx_reg, 12);
    out_append(conn, msg, pos);
}

static void handle_message(DarwinMdnsConn *conn, const uint8_t *hdr, const uint8_t *payload, size_t dlen) {
    uint32_t op = get_be32(hdr + 12);
    const uint8_t *ctx_reg = hdr + 16;
    if (op == MDNS_OP_CONNECTION) {
        uint8_t ok[4] = {0, 0, 0, 0};
        out_append(conn, ok, 4);
        return;
    }
    if (op == MDNS_OP_CANCEL) return;
    if (op == MDNS_OP_QUERY && dlen >= 13) {
        size_t off = 8; // skip flags(4) + interfaceIndex(4)
        if (off + 1 < dlen && payload[off] == 0 && payload[off + 1] != 0) ++off;
        const char *name = (const char *)(payload + off);
        size_t rem = dlen - off;
        const uint8_t *nul = memchr(name, 0, rem);
        if (!nul) return;
        size_t name_size = (size_t)(nul - (const uint8_t *)name) + 1;
        off += name_size;
        uint16_t rrtype = (off + 2 <= dlen) ? get_be16(payload + off) : KERNEL_DNS_A;
        uint16_t rrclass = (off + 4 <= dlen) ? get_be16(payload + off + 2) : KERNEL_DNS_IN;
        MdnsRecord recs[8];
        size_t n = (rrtype == KERNEL_DNS_A || rrtype == KERNEL_DNS_AAAA)
                       ? resolve_dns(conn, name, rrtype, recs, 8)
                       : 0;
        if (!n) {
            emit_query_reply(conn, ctx_reg, name, MDNS_FLAG_ADD, MDNS_ERR_NO_SUCH_RECORD,
                             rrtype, rrclass, NULL, 0, 0);
        } else {
            for (size_t i = 0; i < n; ++i) {
                uint32_t fl = MDNS_FLAG_ADD | (i + 1 < n ? MDNS_FLAG_MORE_COMING : 0);
                emit_query_reply(conn, ctx_reg, name, fl, 0, recs[i].type, rrclass,
                                 recs[i].rdata, recs[i].rdlen, recs[i].ttl);
            }
        }
        return;
    }
    if (op == MDNS_OP_ADDRINFO && dlen >= 13) {
        uint32_t proto = get_be32(payload + 8);
        const char *name = (const char *)(payload + 12);
        const uint8_t *nul = memchr(name, 0, dlen - 12);
        if (!nul) return;
        MdnsRecord recs[12];
        size_t total = 0;
        if (!proto || (proto & 1)) total += resolve_dns(conn, name, KERNEL_DNS_A, recs + total, 8);
        if (!proto || (proto & 2)) total += resolve_dns(conn, name, KERNEL_DNS_AAAA, recs + total, 12 - total);
        if (!total) {
            emit_addrinfo_reply(conn, ctx_reg, name, MDNS_FLAG_ADD, MDNS_ERR_NO_SUCH_RECORD,
                                KERNEL_DNS_A, NULL, 0);
        } else {
            for (size_t i = 0; i < total; ++i) {
                uint32_t fl = MDNS_FLAG_ADD | (i + 1 < total ? MDNS_FLAG_MORE_COMING : 0);
                emit_addrinfo_reply(conn, ctx_reg, name, fl, 0, recs[i].type, recs[i].rdata, recs[i].ttl);
            }
        }
    }
}

static void process_incoming(DarwinMdnsConn *conn, const uint8_t *data, size_t len) {
    if (len && conn->in_len + len <= sizeof(conn->in_buf)) {
        memcpy(conn->in_buf + conn->in_len, data, len);
        conn->in_len += len;
    }
    while (conn->in_len >= MDNS_HDR_LEN) {
        uint32_t dlen = get_be32(conn->in_buf + 4);
        if (dlen > sizeof(conn->in_buf) - MDNS_HDR_LEN) {
            conn->in_len = 0;
            break;
        }
        size_t frame = MDNS_HDR_LEN + dlen;
        if (conn->in_len < frame) break;
        uint8_t hdr[MDNS_HDR_LEN];
        uint8_t payload[1024];
        memcpy(hdr, conn->in_buf, MDNS_HDR_LEN);
        size_t plen = dlen < sizeof(payload) ? dlen : sizeof(payload);
        if (plen) memcpy(payload, conn->in_buf + MDNS_HDR_LEN, plen);
        size_t rem = conn->in_len - frame;
        if (rem) memmove(conn->in_buf, conn->in_buf + frame, rem);
        conn->in_len = rem;
        handle_message(conn, hdr, payload, plen);
    }
}

static int64_t mdns_read(void *obj, void *buffer, size_t size, unsigned flags) {
    (void)flags;
    DarwinMdnsConn *conn = obj;
    size_t avail = conn->out_len - conn->out_pos;
    if (!avail) return -LINUX_EAGAIN;
    size_t take = size < avail ? size : avail;
    memcpy(buffer, conn->out_buf + conn->out_pos, take);
    conn->out_pos += take;
    if (conn->out_pos == conn->out_len) conn->out_pos = conn->out_len = 0;
    return (int64_t)take;
}

static int64_t mdns_write(void *obj, const void *buffer, size_t size, unsigned flags) {
    (void)flags;
    DarwinMdnsConn *conn = obj;
    process_incoming(conn, buffer, size);
    return (int64_t)size;
}

static uint32_t mdns_poll_mask(void *obj) {
    DarwinMdnsConn *conn = obj;
    uint32_t mask = GUEST_EVENT_OUT | GUEST_EVENT_WRNORM;
    if (conn->out_len > conn->out_pos) mask |= GUEST_EVENT_IN | GUEST_EVENT_RDNORM;
    return mask;
}

static int mdns_get_flags(void *obj) {
    DarwinMdnsConn *conn = obj;
    return (int)conn->open_flags;
}

static int mdns_set_flags(void *obj, uint32_t flags) {
    DarwinMdnsConn *conn = obj;
    conn->open_flags = flags;
    return 0;
}

static void ack_errsd_rights(const GuestSockets *sockets, uint64_t ctrl_addr, uint64_t ctrl_len) {
    if (!sockets || !sockets->memory || !sockets->files || !ctrl_addr || ctrl_len < 16 || ctrl_len > 1536) return;
    uint8_t cbuf[1536];
    if (guest_copy_in(sockets->memory, ctrl_addr, cbuf, (size_t)ctrl_len)) return;
    size_t off = 0;
    while (off + 16 <= ctrl_len) {
        uint64_t clen = 0; int32_t clevel = 0, ctype = 0;
        memcpy(&clen, cbuf + off, 8);
        memcpy(&clevel, cbuf + off + 8, 4);
        memcpy(&ctype, cbuf + off + 12, 4);
        if (clen < 16 || off + clen > ctrl_len) break;
        if (clevel == 1 /* LINUX_SOL_SOCKET */ && ctype == 1 /* SCM_RIGHTS */) {
            for (size_t foff = 16; foff + 4 <= clen; foff += 4) {
                int32_t errfd = -1;
                memcpy(&errfd, cbuf + off + foff, 4);
                const GuestFdResource *res = guest_fd_get(sockets->files, errfd);
                if (res && res->ops && res->ops->write) {
                    uint8_t zero[4] = {0, 0, 0, 0};
                    (void)res->ops->write(res->metadata, zero, 4, 0);
                }
            }
        }
        off += ((size_t)clen + 7) & ~(size_t)7;
    }
}

static int64_t mdns_socket_call(void *obj, const GuestSockets *sockets, unsigned op, const uint64_t args[6]) {
    DarwinMdnsConn *conn = obj;
    switch (op) {
    case KSOCK_SENDTO: {
        size_t len = (size_t)args[2];
        if (!len) return 0;
        if (len > MDNS_BUF_CAP) len = MDNS_BUF_CAP;
        uint8_t tmp[MDNS_BUF_CAP];
        if (guest_copy_in(sockets->memory, args[1], tmp, len)) return -LINUX_EFAULT;
        process_incoming(conn, tmp, len);
        return (int64_t)len;
    }
    case KSOCK_RECVFROM: {
        size_t len = (size_t)args[2];
        if (!len) return 0;
        size_t avail = conn->out_len - conn->out_pos;
        if (!avail) return -LINUX_EAGAIN;
        size_t take = len < avail ? len : avail;
        if (guest_copy_out(sockets->memory, args[1], conn->out_buf + conn->out_pos, take)) return -LINUX_EFAULT;
        conn->out_pos += take;
        if (conn->out_pos == conn->out_len) conn->out_pos = conn->out_len = 0;
        return (int64_t)take;
    }
    case KSOCK_SENDMSG: {
        GuestSocketMessage msg;
        if (guest_copy_in(sockets->memory, args[1], &msg, sizeof(msg))) return -LINUX_EFAULT;
        if (msg.control && msg.control_length) ack_errsd_rights(sockets, msg.control, msg.control_length);
        size_t total = 0;
        uint64_t vcount = msg.vector_count > 16 ? 16 : msg.vector_count;
        for (uint64_t i = 0; i < vcount; ++i) {
            GuestIOVec iov;
            if (guest_copy_in(sockets->memory, msg.vectors + i * sizeof(iov), &iov, sizeof(iov)))
                return -LINUX_EFAULT;
            size_t rem = iov.length;
            uint64_t off = 0;
            while (rem > 0) {
                uint8_t tmp[1024];
                size_t chunk = rem > sizeof(tmp) ? sizeof(tmp) : rem;
                if (guest_copy_in(sockets->memory, iov.base.value + off, tmp, chunk)) return -LINUX_EFAULT;
                process_incoming(conn, tmp, chunk);
                off += chunk;
                rem -= chunk;
                total += chunk;
            }
        }
        return (int64_t)total;
    }
    case KSOCK_RECVMSG: {
        GuestSocketMessage msg;
        if (guest_copy_in(sockets->memory, args[1], &msg, sizeof(msg))) return -LINUX_EFAULT;
        size_t avail = conn->out_len - conn->out_pos;
        if (!avail) return -LINUX_EAGAIN;
        size_t total = 0;
        uint64_t vcount = msg.vector_count > 16 ? 16 : msg.vector_count;
        for (uint64_t i = 0; i < vcount && conn->out_len > conn->out_pos; ++i) {
            GuestIOVec iov;
            if (guest_copy_in(sockets->memory, msg.vectors + i * sizeof(iov), &iov, sizeof(iov)))
                return -LINUX_EFAULT;
            size_t take = conn->out_len - conn->out_pos;
            if (take > iov.length) take = iov.length;
            if (take && guest_copy_out(sockets->memory, iov.base.value, conn->out_buf + conn->out_pos, take))
                return -LINUX_EFAULT;
            conn->out_pos += take;
            total += take;
        }
        if (conn->out_pos == conn->out_len) conn->out_pos = conn->out_len = 0;
        msg.control_length = 0;
        msg.flags = 0;
        (void)guest_copy_out(sockets->memory, args[1], &msg, sizeof(msg));
        return (int64_t)total;
    }
    case KSOCK_SETSOCKOPT:
    case KSOCK_SHUTDOWN:
        return 0;
    case KSOCK_GETSOCKOPT: {
        uint32_t optlen = 0;
        if (args[4] && guest_copy_in(sockets->memory, args[4], &optlen, sizeof(optlen))) return -LINUX_EFAULT;
        int32_t zero = 0;
        if (args[3] && optlen >= 4) {
            if (guest_copy_out(sockets->memory, args[3], &zero, sizeof(zero))) return -LINUX_EFAULT;
            optlen = 4;
            if (args[4]) (void)guest_copy_out(sockets->memory, args[4], &optlen, sizeof(optlen));
        }
        return 0;
    }
    default:
        return -LINUX_EOPNOTSUPP;
    }
}

static void mdns_close(GuestFdResource resource) {
    free(resource.metadata);
}

static const KernelFileOps darwin_mdns_ops = {
    .scope = KSCOPE_PROCESS,
    .read = mdns_read,
    .write = mdns_write,
    .poll_mask = mdns_poll_mask,
    .get_flags = mdns_get_flags,
    .set_flags = mdns_set_flags,
    .socket_call = mdns_socket_call,
};

int darwin_mdns_connect(KernelTask *task, int fd) {
    if (!task || !task->process || !task->process->files || !task->process->files->table)
        return -LINUX_EBADF;
    GuestFdTable *table = task->process->files->table;
    const GuestFdResource *cur = guest_fd_get(table, fd);
    if (!cur) return -LINUX_EBADF;
    DarwinMdnsConn *conn = calloc(1, sizeof(*conn));
    if (!conn) return -LINUX_ENOMEM;
    conn->process = task->process;
    if (cur->ops && cur->ops->get_flags)
        conn->open_flags = cur->ops->get_flags(cur->metadata);
    GuestFdResource res = {
        .kind = GUEST_FILE_KERNEL,
        .metadata = conn,
        .ops = &darwin_mdns_ops,
        .close = mdns_close,
    };
    // guest_fd_replace takes ownership of `res` (and invokes mdns_close on error).
    return guest_fd_replace(table, fd, res);
}
