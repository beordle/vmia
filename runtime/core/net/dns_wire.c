// DNS messages on the wire (dns_wire.h).

#include "dns_wire.h"

#include <string.h>

enum {
    FLAG_QR = 0x8000,
    FLAG_TC = 0x0200,
    FLAG_RD = 0x0100,
    FLAG_RA = 0x0080,
    FLAG_CD = 0x0010,
    NAME_WIRE_MAX = 255,
    LABEL_MAX = 63,
    POINTER = 0xc0,
};

static uint16_t get16(const uint8_t *at) { return (uint16_t)(at[0] << 8 | at[1]); }

static void put16(uint8_t *at, uint16_t value) {
    at[0] = (uint8_t)(value >> 8);
    at[1] = (uint8_t)value;
}

static void put32(uint8_t *at, uint32_t value) {
    put16(at, (uint16_t)(value >> 16));
    put16(at + 2, (uint16_t)value);
}

// A byte a label of a host name may hold.
static int label_byte(uint8_t c) { return c > 0x20 && c < 0x7f && c != '.' && c != '\\'; }

int kernel_dns_read_name(const uint8_t *message, size_t size, size_t *offset, char *text) {
    size_t at = *offset, end = 0, length = 0, wire = 1;
    // Every pointer goes back, before the pointer before it: the walk ends.
    size_t limit = at;
    for (;;) {
        if (at >= size) return -1;
        uint8_t byte = message[at];
        if ((byte & POINTER) == POINTER) {
            if (at + 1 >= size) return -1;
            size_t target = (size_t)(byte & ~POINTER) << 8 | message[at + 1];
            if (!end) end = at + 2;
            if (target >= limit) return -1;
            limit = at = target;
            continue;
        }
        if (byte & POINTER) return -1; // the extended label types (0x40, 0x80) are not used
        if (!byte) {
            ++at;
            break;
        }
        if (at + 1 + byte > size || (wire += 1u + byte) > NAME_WIRE_MAX) return -1;
        if (length) text[length++] = '.';
        for (size_t i = 0; i < byte; ++i) {
            uint8_t c = message[at + 1 + i];
            if (!label_byte(c)) return -1;
            text[length++] = (char)c;
        }
        at += 1u + byte;
    }
    text[length] = 0;
    *offset = end ? end : at;
    return 0;
}

size_t kernel_dns_write_name(const char *text, uint8_t *out, size_t capacity) {
    size_t length = strlen(text), at = 0;
    if (length && text[length - 1] == '.') --length;
    if (length > KERNEL_DNS_TEXT_MAX) return 0;
    for (size_t start = 0; start < length;) {
        const char *dot = memchr(text + start, '.', length - start);
        size_t label = (dot ? (size_t)(dot - text) : length) - start;
        if (!label || label > LABEL_MAX || at + 1 + label >= capacity) return 0;
        out[at++] = (uint8_t)label;
        for (size_t i = 0; i < label; ++i) {
            if (!label_byte((uint8_t)text[start + i])) return 0;
            out[at++] = (uint8_t)text[start + i];
        }
        start += label + 1;
        if (dot && start == length) return 0; // "a..": an empty label
    }
    if (at >= capacity) return 0;
    out[at++] = 0;
    return at;
}

int kernel_dns_read_record(const uint8_t *message, size_t size, size_t *offset, KernelDnsRecord *record) {
    size_t at = *offset;
    if (kernel_dns_read_name(message, size, &at, record->name) || size - at < 10) return -1;
    record->type = get16(message + at);
    record->rclass = get16(message + at + 2);
    record->ttl = (uint32_t)get16(message + at + 4) << 16 | get16(message + at + 6);
    record->length = get16(message + at + 8);
    record->data = at + 10;
    if (size - record->data < record->length) return -1;
    *offset = record->data + record->length;
    return 0;
}

int kernel_dns_parse_query(const uint8_t *message, size_t size, KernelDnsQuery *query) {
    memset(query, 0, sizeof(*query));
    query->udp_size = KERNEL_DNS_UDP_SIZE;
    if (size < KERNEL_DNS_HEADER) return -1;
    query->id = get16(message);
    query->flags = get16(message + 2);
    if (query->flags & FLAG_QR) return -1;
    if ((query->flags >> 11 & 0xf) != 0) return KERNEL_DNS_NOTIMP; // only QUERY
    if (get16(message + 4) != 1) return KERNEL_DNS_FORMERR;
    size_t at = KERNEL_DNS_HEADER;
    if (kernel_dns_read_name(message, size, &at, query->name) || size - at < 4) return KERNEL_DNS_FORMERR;
    query->type = get16(message + at);
    query->qclass = get16(message + at + 2);
    at += 4;
    // The other sections: an OPT record says how large a UDP reply may be.
    unsigned records = (unsigned)get16(message + 6) + get16(message + 8) + get16(message + 10);
    for (unsigned i = 0; i < records; ++i) {
        KernelDnsRecord record;
        if (kernel_dns_read_record(message, size, &at, &record)) return KERNEL_DNS_FORMERR;
        if (record.type == KERNEL_DNS_OPT && record.rclass > KERNEL_DNS_UDP_SIZE) query->udp_size = record.rclass;
    }
    query->has_question = 1;
    return 0;
}

// The header of a response to `query`: QR and RA set, its opcode, RD and CD kept.
static void put_header(const KernelDnsQuery *query, uint8_t rcode, uint8_t *out) {
    memset(out, 0, KERNEL_DNS_HEADER);
    put16(out, query->id);
    put16(out + 2, (uint16_t)(FLAG_QR | FLAG_RA | (query->flags & (0x7800 | FLAG_RD | FLAG_CD)) | (rcode & 0xf)));
    put16(out + 4, query->has_question);
}

size_t kernel_dns_encode(const KernelDnsQuery *query, const KernelDnsAnswer *answer, uint8_t *out, size_t capacity) {
    if (capacity < KERNEL_DNS_HEADER) return 0;
    put_header(query, answer->rcode, out);
    size_t at = KERNEL_DNS_HEADER;
    if (query->has_question) {
        size_t name = kernel_dns_write_name(query->name, out + at, capacity - at);
        if (!name || capacity - at - name < 4) return 0;
        at += name;
        put16(out + at, query->type);
        put16(out + at + 2, query->qclass);
        at += 4;
    }
    size_t question_end = at, owner = KERNEL_DNS_HEADER; // where the name records are of is written
    unsigned count = 0;
    int complete = 1;
    // A record's fixed part: the owner as a pointer, TYPE, CLASS, TTL, RDLENGTH.
    enum { FIXED = 2 + 10 };
    for (size_t i = 0; query->has_question && complete && i < answer->alias_count; ++i) {
        size_t name = capacity - at > FIXED ? kernel_dns_write_name(answer->aliases[i], out + at + FIXED,
                                                                     capacity - at - FIXED)
                                            : 0;
        if (!name || at + FIXED > 0x3fff) {
            complete = 0;
            break;
        }
        put16(out + at, (uint16_t)(POINTER << 8 | owner));
        put16(out + at + 2, KERNEL_DNS_CNAME);
        put16(out + at + 4, KERNEL_DNS_IN);
        put32(out + at + 6, answer->ttl);
        put16(out + at + 10, (uint16_t)name);
        owner = at + FIXED;
        at += FIXED + name;
        ++count;
    }
    for (size_t i = 0; query->has_question && complete && i < answer->address_count; ++i) {
        int ipv4 = kernel_net_is_ipv4(&answer->addresses[i]);
        size_t data = ipv4 ? 4 : 16;
        if (capacity - at < FIXED + data) {
            complete = 0;
            break;
        }
        put16(out + at, (uint16_t)(POINTER << 8 | owner));
        put16(out + at + 2, ipv4 ? KERNEL_DNS_A : KERNEL_DNS_AAAA);
        put16(out + at + 4, KERNEL_DNS_IN);
        put32(out + at + 6, answer->ttl);
        put16(out + at + 10, (uint16_t)data);
        memcpy(out + at + FIXED, answer->addresses[i].bytes + (ipv4 ? 12 : 0), data);
        at += FIXED + data;
        ++count;
    }
    if (!complete) {
        put16(out + 2, get16(out + 2) | FLAG_TC);
        return question_end;
    }
    put16(out + 6, (uint16_t)count);
    return at;
}

size_t kernel_dns_error(const uint8_t *message, size_t size, uint8_t rcode, uint8_t *out, size_t capacity) {
    KernelDnsQuery query;
    int parsed = kernel_dns_parse_query(message, size, &query);
    if (parsed < 0) return 0;
    return kernel_dns_encode(&query, &(KernelDnsAnswer){.rcode = parsed ? (uint8_t)parsed : rcode}, out, capacity);
}

size_t kernel_dns_truncate(uint8_t *message, size_t size, size_t limit) {
    if (size <= limit) return size;
    if (size < KERNEL_DNS_HEADER) return 0;
    size_t at = KERNEL_DNS_HEADER;
    char name[KERNEL_DNS_TEXT_MAX + 1];
    if (get16(message + 4) == 1) {
        if (kernel_dns_read_name(message, size, &at, name) || size - at < 4) return 0;
        at += 4;
    } else {
        put16(message + 4, 0);
    }
    if (at > limit) return 0;
    put16(message + 2, get16(message + 2) | FLAG_TC);
    memset(message + 6, 0, 6); // no answer, authority or additional records
    return at;
}
