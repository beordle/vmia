#ifndef ELF_RUNTIME_CORE_NET_DNS_WIRE_H
#define ELF_RUNTIME_CORE_NET_DNS_WIRE_H

// DNS messages on the wire (RFC 1035, with the EDNS OPT record of RFC 6891): the one place that
// reads and writes them, for the instance's DNS strategies (core/net/dns.h) and for the socket
// code that frames them over TCP (refactor/10-network.md, "DNS").
//
// Reading is bounds-checked throughout and never trusts a count or a length: a name is at most
// 255 bytes on the wire, its labels at most 63, and a compression pointer must point before the
// place it is read at, so a message cannot make the reader loop or run past its end. Names are
// read into text ("www.example.com", no trailing dot; "" for the root) and only names a host
// name can have are taken: labels of printable ASCII without '.' or '\'.
//
// Pure: no host calls.

#include "identity.h"

#include <stddef.h>
#include <stdint.h>

enum {
    KERNEL_DNS_HEADER = 12,   // bytes of the header
    KERNEL_DNS_TEXT_MAX = 253, // characters of a name in text, without the trailing dot
    KERNEL_DNS_UDP_SIZE = 512, // the largest UDP reply a client without EDNS takes
};

// Record types and classes this code knows by name; a query may carry any other.
enum {
    KERNEL_DNS_A = 1,
    KERNEL_DNS_CNAME = 5,
    KERNEL_DNS_AAAA = 28,
    KERNEL_DNS_OPT = 41,
    KERNEL_DNS_ANY = 255,
    KERNEL_DNS_IN = 1,
};

// Response codes.
enum {
    KERNEL_DNS_NOERROR = 0,
    KERNEL_DNS_FORMERR = 1,
    KERNEL_DNS_SERVFAIL = 2,
    KERNEL_DNS_NXDOMAIN = 3,
    KERNEL_DNS_NOTIMP = 4,
    KERNEL_DNS_REFUSED = 5,
};

// The question of a standard query.
typedef struct {
    uint16_t id;
    uint16_t flags;    // the header's flags word, as sent (RD and CD are answered back)
    uint16_t type;     // KERNEL_DNS_A, _AAAA, ... (QTYPE)
    uint16_t qclass;   // KERNEL_DNS_IN, ... (QCLASS)
    uint16_t udp_size; // the largest UDP reply the client takes: its EDNS size, at least 512
    uint8_t has_question; // 0 when the message was refused before its question was read
    char name[KERNEL_DNS_TEXT_MAX + 1]; // QNAME as text, its case as sent
} KernelDnsQuery;

// Reads the query in message[0..size). Returns 0 for a standard query with one question; the
// response code to answer with for one that is not (FORMERR: malformed, NOTIMP: another opcode),
// with query->id and flags set; or -1 for bytes to drop (shorter than a header, or a response).
int kernel_dns_parse_query(const uint8_t *message, size_t size, KernelDnsQuery *query);

// Reads the name at message[*offset], following compression pointers, as text into `text`
// (KERNEL_DNS_TEXT_MAX + 1 bytes); *offset moves past it where it is written (past the first
// pointer, if any). 0, or -1 for a malformed name.
int kernel_dns_read_name(const uint8_t *message, size_t size, size_t *offset, char *text);

// Writes `text` as an uncompressed name ("" and "." are the root). Returns its length, or 0 when
// it is not a host name this code reads back or does not fit.
size_t kernel_dns_write_name(const char *text, uint8_t *out, size_t capacity);

// A resource record, as kernel_dns_read_record finds it.
typedef struct {
    char name[KERNEL_DNS_TEXT_MAX + 1];
    uint16_t type, rclass;
    uint32_t ttl;
    uint16_t length; // of its data, which is message[data .. data + length)
    size_t data;
} KernelDnsRecord;

// Reads the record at message[*offset] and moves *offset past it. 0, or -1 for a malformed one.
int kernel_dns_read_record(const uint8_t *message, size_t size, size_t *offset, KernelDnsRecord *record);

// What a response says, beyond the question it repeats.
typedef struct {
    uint8_t rcode;
    uint32_t ttl;
    // A chain of CNAME records from the question's name: aliases[0] is the name's canonical name,
    // aliases[1] that one's, and so on.
    const char (*aliases)[KERNEL_DNS_TEXT_MAX + 1];
    size_t alias_count;
    // A and AAAA records of the last name of the chain (an IPv4 address gives an A record).
    const KernelNetAddress *addresses;
    size_t address_count;
} KernelDnsAnswer;

// Writes the response to `query`, compressed. One that does not fit in `capacity` is truncated as
// a server truncates it (kernel_dns_truncate). Returns its length, or 0 when not even the header
// and question fit.
size_t kernel_dns_encode(const KernelDnsQuery *query, const KernelDnsAnswer *answer, uint8_t *out, size_t capacity);

// Writes the response with `rcode` and no records to the query message[0..size) (FORMERR or
// NOTIMP instead for one that kernel_dns_parse_query does not take). Returns its length, or 0 for
// bytes that are not a query to answer.
size_t kernel_dns_error(const uint8_t *message, size_t size, uint8_t rcode, uint8_t *out, size_t capacity);

// Cuts the response message[0..size) down to `limit` bytes, as a server does for a UDP client:
// when it is longer, only its header and question stay, with TC set, so that the client asks
// again over TCP. Returns the new size; 0 for a response with a malformed question.
size_t kernel_dns_truncate(uint8_t *message, size_t size, size_t limit);

#endif
