// DNS in core/net: messages on the wire (dns_wire.h), malformed ones included; the instance's
// name table (dns_map.h); the rules, each strategy and the chain (dns.h); and the configured egress
// handler's DNS hook and its audit (egress.h).

#include "check.h"

#include "core/linux_errno.h"
#include "core/net/dns.h"
#include "core/net/dns_map.h"
#include "core/net/dns_wire.h"
#include "core/net/egress.h"

#include <stdlib.h>
#include <string.h>

static KernelNetAddress ipv4(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    const uint8_t bytes[4] = {a, b, c, d};
    return kernel_net_ipv4(bytes);
}

static KernelNetEndpoint server(uint8_t a, uint8_t b, uint8_t c, uint8_t d, uint16_t port) {
    return (KernelNetEndpoint){.family = KERNEL_NET_INET, .port = port, .address = {a, b, c, d}};
}

// A query for `name` of `type`, id 0x1234 with RD; returns its size.
static size_t make_query(const char *name, uint16_t type, uint8_t *out) {
    static const uint8_t header[12] = {0x12, 0x34, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0};
    memcpy(out, header, sizeof(header));
    size_t at = 12 + kernel_dns_write_name(name, out + 12, 256);
    out[at++] = (uint8_t)(type >> 8);
    out[at++] = (uint8_t)type;
    out[at++] = 0;
    out[at++] = 1;
    return at;
}

static uint16_t get16(const uint8_t *at) { return (uint16_t)(at[0] << 8 | at[1]); }

enum { TYPE_MX = 15, TYPE_TXT = 16 };

// ---- The wire ---------------------------------------------------------------------------------------

static void test_names(void) {
    uint8_t wire[300];
    char text[KERNEL_DNS_TEXT_MAX + 1];
    CHECK_EQ(kernel_dns_write_name("example.test", wire, sizeof(wire)), 14);
    CHECK(!memcmp(wire, "\7example\4test\0", 14));
    CHECK_EQ(kernel_dns_write_name("example.test.", wire, sizeof(wire)), 14); // absolute: the same
    CHECK_EQ(kernel_dns_write_name("", wire, sizeof(wire)), 1);                // the root
    CHECK_EQ(kernel_dns_write_name("a..b", wire, sizeof(wire)), 0);            // an empty label
    CHECK_EQ(kernel_dns_write_name(".a", wire, sizeof(wire)), 0);
    CHECK_EQ(kernel_dns_write_name("a b", wire, sizeof(wire)), 0);             // a byte no label holds
    CHECK_EQ(kernel_dns_write_name("example.test", wire, 13), 0);              // no room for the root
    char label[70];
    memset(label, 'a', 64);
    label[64] = 0;
    CHECK_EQ(kernel_dns_write_name(label, wire, sizeof(wire)), 0); // a label of 64
    label[63] = 0;
    CHECK_EQ(kernel_dns_write_name(label, wire, sizeof(wire)), 65);
    char longest[KERNEL_DNS_TEXT_MAX + 2];
    memset(longest, 'a', sizeof(longest) - 1);
    for (size_t i = 63; i < sizeof(longest) - 1; i += 64) longest[i] = '.';
    longest[KERNEL_DNS_TEXT_MAX] = 0;
    CHECK_EQ(kernel_dns_write_name(longest, wire, sizeof(wire)), KERNEL_DNS_TEXT_MAX + 2);
    longest[KERNEL_DNS_TEXT_MAX] = 'a', longest[KERNEL_DNS_TEXT_MAX + 1] = 0;
    CHECK_EQ(kernel_dns_write_name(longest, wire, sizeof(wire)), 0);

    // Compression: a pointer back to an earlier name, after labels of its own.
    uint8_t message[] = {[12] = 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 4, 't', 'e', 's', 't', 0,
                         [26] = 3, 'w', 'w', 'w', 0xc0, 12};
    size_t offset = 26;
    CHECK_EQ(kernel_dns_read_name(message, sizeof(message), &offset, text), 0);
    CHECK(!strcmp(text, "www.example.test"));
    CHECK_EQ(offset, sizeof(message));
    // A pointer to itself, forward, or past the end; a loop of two; a cut-short pointer or label.
    uint8_t self[] = {[12] = 0xc0, 12};
    offset = 12;
    CHECK_EQ(kernel_dns_read_name(self, sizeof(self), &offset, text), -1);
    uint8_t forward[] = {[12] = 0xc0, 14, 0};
    offset = 12;
    CHECK_EQ(kernel_dns_read_name(forward, sizeof(forward), &offset, text), -1);
    uint8_t loop[] = {[12] = 1, 'a', 0xc0, 16, 1, 'b', 0xc0, 12};
    offset = 16;
    CHECK_EQ(kernel_dns_read_name(loop, sizeof(loop), &offset, text), -1);
    uint8_t cut[] = {[12] = 0xc0};
    offset = 12;
    CHECK_EQ(kernel_dns_read_name(cut, sizeof(cut), &offset, text), -1);
    uint8_t short_label[] = {[12] = 5, 'a', 'b'};
    offset = 12;
    CHECK_EQ(kernel_dns_read_name(short_label, sizeof(short_label), &offset, text), -1);
    uint8_t unterminated[] = {[12] = 1, 'a'};
    offset = 12;
    CHECK_EQ(kernel_dns_read_name(unterminated, sizeof(unterminated), &offset, text), -1);
    uint8_t extended[] = {[12] = 0x41, 0};
    offset = 12;
    CHECK_EQ(kernel_dns_read_name(extended, sizeof(extended), &offset, text), -1);
    uint8_t dotted[] = {[12] = 3, 'a', '.', 'b', 0};
    offset = 12;
    CHECK_EQ(kernel_dns_read_name(dotted, sizeof(dotted), &offset, text), -1);
    // Longer than 255 bytes on the wire, by pointers that each go back.
    uint8_t chain[12 + 5 * 64];
    memset(chain, 0, sizeof(chain));
    for (size_t i = 0; i < 5; ++i) {
        uint8_t *at = chain + 12 + i * 64;
        at[0] = 60;
        memset(at + 1, 'x', 60);
        if (i) at[61] = 0xc0, at[62] = (uint8_t)(12 + (i - 1) * 64);
    }
    offset = 12 + 4 * 64;
    CHECK_EQ(kernel_dns_read_name(chain, sizeof(chain), &offset, text), -1);
    offset = 12 + 3 * 64; // four labels of 60: 245 bytes
    CHECK_EQ(kernel_dns_read_name(chain, sizeof(chain), &offset, text), 0);
}

static void test_parse_query(void) {
    uint8_t message[512];
    KernelDnsQuery query;
    size_t size = make_query("Example.Test", KERNEL_DNS_AAAA, message);
    CHECK_EQ(kernel_dns_parse_query(message, size, &query), 0);
    CHECK_EQ(query.id, 0x1234);
    CHECK_EQ(query.type, KERNEL_DNS_AAAA);
    CHECK_EQ(query.qclass, KERNEL_DNS_IN);
    CHECK_EQ(query.udp_size, KERNEL_DNS_UDP_SIZE);
    CHECK(query.has_question && !strcmp(query.name, "Example.Test"));
    // Every cut-short query is refused (FORMERR) or dropped, never read past its end.
    for (size_t cut = 0; cut < size; ++cut) CHECK(kernel_dns_parse_query(message, cut, &query) != 0);
    CHECK_EQ(kernel_dns_parse_query(message, 11, &query), -1); // shorter than a header: dropped
    // An OPT record says the client takes larger UDP replies.
    static const uint8_t opt[] = {0, 0, 41, 0x04, 0xd0, 0, 0, 0, 0, 0, 0};
    memcpy(message + size, opt, sizeof(opt));
    message[11] = 1;
    CHECK_EQ(kernel_dns_parse_query(message, size + sizeof(opt), &query), 0);
    CHECK_EQ(query.udp_size, 1232);
    CHECK_EQ(kernel_dns_parse_query(message, size + sizeof(opt) - 1, &query), KERNEL_DNS_FORMERR);
    message[11] = 0;
    // A response is dropped; another opcode is not implemented; not one question is malformed.
    message[2] |= 0x80;
    CHECK_EQ(kernel_dns_parse_query(message, size, &query), -1);
    message[2] = 0x01 | 2 << 3; // STATUS
    CHECK_EQ(kernel_dns_parse_query(message, size, &query), KERNEL_DNS_NOTIMP);
    message[2] = 0x01;
    message[5] = 2;
    CHECK_EQ(kernel_dns_parse_query(message, size, &query), KERNEL_DNS_FORMERR);
    message[5] = 0;
    CHECK_EQ(kernel_dns_parse_query(message, size, &query), KERNEL_DNS_FORMERR);
    // Records counted that are not there.
    message[5] = 1;
    message[7] = 0xff;
    CHECK_EQ(kernel_dns_parse_query(message, size, &query), KERNEL_DNS_FORMERR);
    // Random bytes never crash it, nor read beyond them.
    srand(7);
    for (int round = 0; round < 20000; ++round) {
        size_t length = (size_t)(rand() % 64);
        uint8_t *noise = malloc(length ? length : 1);
        for (size_t i = 0; i < length; ++i) noise[i] = (uint8_t)rand();
        if (length > 5 && round % 2) noise[4] = 0, noise[5] = 1, noise[2] &= 0x07; // mostly a query
        int result = kernel_dns_parse_query(noise, length, &query);
        CHECK(result == -1 || result == 0 || result == KERNEL_DNS_FORMERR || result == KERNEL_DNS_NOTIMP);
        free(noise);
    }
}

static void test_encode(void) {
    uint8_t message[512], reply[512];
    KernelDnsQuery query;
    size_t size = make_query("www.example.test", KERNEL_DNS_A, message);
    CHECK_EQ(kernel_dns_parse_query(message, size, &query), 0);
    char aliases[2][KERNEL_DNS_TEXT_MAX + 1] = {"cdn.example.net", "edge.example.net"};
    KernelNetAddress addresses[2] = {ipv4(192, 0, 2, 1), ipv4(192, 0, 2, 2)};
    KernelDnsAnswer answer = {.ttl = 300, .aliases = aliases, .alias_count = 2, .addresses = addresses, .address_count = 2};
    size_t length = kernel_dns_encode(&query, &answer, reply, sizeof(reply));
    CHECK(length > size);
    CHECK_EQ(get16(reply), 0x1234);
    CHECK_EQ(get16(reply + 2), 0x8180); // QR, RD kept, RA, NOERROR
    CHECK_EQ(get16(reply + 4), 1);
    CHECK_EQ(get16(reply + 6), 4);
    CHECK(!memcmp(reply + 12, message + 12, size - 12)); // the question, as asked
    // The records read back: each owner is the name before it, by a pointer.
    size_t at = size;
    KernelDnsRecord record;
    CHECK_EQ(kernel_dns_read_record(reply, length, &at, &record), 0);
    CHECK(!strcmp(record.name, "www.example.test") && record.type == KERNEL_DNS_CNAME && record.ttl == 300);
    size_t data = record.data;
    char text[KERNEL_DNS_TEXT_MAX + 1];
    CHECK_EQ(kernel_dns_read_name(reply, length, &data, text), 0);
    CHECK(!strcmp(text, "cdn.example.net"));
    CHECK_EQ(kernel_dns_read_record(reply, length, &at, &record), 0);
    CHECK(!strcmp(record.name, "cdn.example.net") && record.type == KERNEL_DNS_CNAME);
    CHECK_EQ(kernel_dns_read_record(reply, length, &at, &record), 0);
    CHECK(!strcmp(record.name, "edge.example.net") && record.type == KERNEL_DNS_A && record.length == 4);
    CHECK(!memcmp(reply + record.data, "\xc0\x00\x02\x01", 4));
    CHECK_EQ(kernel_dns_read_record(reply, length, &at, &record), 0);
    CHECK_EQ(at, length);
    // Where it does not fit: the question alone, with TC, so that the client asks over TCP.
    size_t small = kernel_dns_encode(&query, &answer, reply, size + 20);
    CHECK_EQ(small, size);
    CHECK(get16(reply + 2) & 0x0200);
    CHECK_EQ(get16(reply + 6), 0);
    CHECK_EQ(kernel_dns_encode(&query, &answer, reply, size - 1), 0); // not even the question
    // An error reply to any query, also a malformed one; nothing for a response.
    length = kernel_dns_error(message, size, KERNEL_DNS_SERVFAIL, reply, sizeof(reply));
    CHECK_EQ(length, size);
    CHECK_EQ(reply[3] & 0xf, KERNEL_DNS_SERVFAIL);
    message[5] = 2;
    length = kernel_dns_error(message, size, KERNEL_DNS_SERVFAIL, reply, sizeof(reply));
    CHECK_EQ(length, 12);
    CHECK_EQ(reply[3] & 0xf, KERNEL_DNS_FORMERR);
    message[5] = 1;
    message[2] |= 0x80;
    CHECK_EQ(kernel_dns_error(message, size, KERNEL_DNS_SERVFAIL, reply, sizeof(reply)), 0);
    message[2] &= 0x7f;
    // A reply that came over TCP, cut down to a UDP client's size: the question and TC.
    size_t full = kernel_dns_encode(&query, &answer, reply, sizeof(reply));
    CHECK_EQ(kernel_dns_truncate(reply, full, full), full);
    CHECK_EQ(kernel_dns_truncate(reply, full, size + 1), size);
    CHECK(get16(reply + 2) & 0x0200);
    CHECK_EQ(get16(reply + 6), 0);
    CHECK_EQ(kernel_dns_truncate(reply, full, 8), 0);
}

// ---- The name table ---------------------------------------------------------------------------------

static KernelDnsPool pool(KernelNetAddress base, uint8_t prefix) {
    return (KernelDnsPool){.base = base, .prefix = prefix, .ipv6 = !kernel_net_is_ipv4(&base), .configured = 1};
}

static void test_map(void) {
    KernelDnsPrivateMap private;
    const KernelDnsMapAccess *map = kernel_dns_map_private(&private);
    KernelDnsMapping mapping = {.name = "example.test"};
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_ALLOCATE, &mapping), -LINUX_ENOENT); // no pools yet
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_POOLS, &mapping), -LINUX_ENOENT);
    // 198.18.0.0/30 and 2001:db8::/126: two addresses each to give out.
    KernelNetAddress v6 = {{0x20, 0x01, 0x0d, 0xb8}};
    KernelDnsMapping pools = {.pools = {pool(ipv4(198, 18, 0, 0), 30), pool(v6, 126)}};
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_CONFIGURE, &pools), 0);
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_CONFIGURE, &pools), 0); // the same again
    KernelDnsMapping other = {.pools = {pool(ipv4(198, 18, 0, 0), 15)}};
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_CONFIGURE, &other), -LINUX_EINVAL);
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_POOLS, &other), 0);
    CHECK_EQ(other.pools[0].prefix, 30);

    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_ALLOCATE, &mapping), 0);
    CHECK_EQ(mapping.index, 1);
    KernelNetAddress expected = ipv4(198, 18, 0, 1);
    CHECK(kernel_net_address_equal(&mapping.address, &expected));
    CHECK_EQ(mapping.address6.bytes[15], 1);
    KernelDnsMapping upper = {.name = "EXAMPLE.Test"};
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_ALLOCATE, &upper), 0); // names are not case-sensitive
    CHECK_EQ(upper.index, 1);
    KernelDnsMapping second = {.name = "second.test"};
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_ALLOCATE, &second), 0);
    CHECK_EQ(second.index, 2);
    // Back from either address to the name.
    KernelDnsMapping find = {.address = second.address};
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_FIND, &find), 0);
    CHECK(!strcmp(find.name, "second.test"));
    find = (KernelDnsMapping){.address = mapping.address6};
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_FIND, &find), 0);
    CHECK(!strcmp(find.name, "example.test"));
    // The pool's network and broadcast addresses, and one outside.
    find = (KernelDnsMapping){.address = ipv4(198, 18, 0, 3)};
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_FIND, &find), -LINUX_ENOENT);
    find = (KernelDnsMapping){.address = ipv4(198, 18, 0, 0)};
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_FIND, &find), -LINUX_ENOENT);
    find = (KernelDnsMapping){.address = ipv4(192, 0, 2, 1)};
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_FIND, &find), -LINUX_EADDRNOTAVAIL);
    // Full: the name used longest ago gives its address up. example.test was looked up last.
    find = (KernelDnsMapping){.address = mapping.address};
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_FIND, &find), 0);
    KernelDnsMapping third = {.name = "third.test"};
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_ALLOCATE, &third), 0);
    CHECK_EQ(third.index, 2);
    find = (KernelDnsMapping){.address = second.address};
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_FIND, &find), 0);
    CHECK(!strcmp(find.name, "third.test"));

    // Every name, in turn; and put back into another table at the same indexes.
    KernelDnsPrivateMap copy;
    const KernelDnsMapAccess *restored = kernel_dns_map_private(&copy);
    CHECK_EQ(restored->apply(restored, KERNEL_DNS_MAP_CONFIGURE, &pools), 0);
    KernelDnsMapping each = {0};
    int count = 0;
    while (!map->apply(map, KERNEL_DNS_MAP_NEXT, &each)) {
        ++count;
        KernelDnsMapping insert = {.index = each.index};
        memcpy(insert.name, each.name, sizeof(insert.name));
        CHECK_EQ(restored->apply(restored, KERNEL_DNS_MAP_INSERT, &insert), 0);
        CHECK_EQ(restored->apply(restored, KERNEL_DNS_MAP_INSERT, &insert), -LINUX_EEXIST);
    }
    CHECK_EQ(count, 2);
    find = (KernelDnsMapping){.address = third.address};
    CHECK_EQ(restored->apply(restored, KERNEL_DNS_MAP_FIND, &find), 0);
    CHECK(!strcmp(find.name, "third.test"));
    KernelDnsMapping bad = {.index = 3, .name = "x.test"}; // beyond the pools
    CHECK_EQ(restored->apply(restored, KERNEL_DNS_MAP_INSERT, &bad), -LINUX_EINVAL);

    // The pool math of a large pool: indexes go past a byte.
    KernelDnsPool large = pool(ipv4(198, 18, 0, 0), 15);
    KernelNetAddress address = kernel_dns_pool_address(&large, 0x1ff);
    CHECK(!memcmp(address.bytes + 12, "\xc6\x12\x01\xff", 4));
    uint32_t index = 0;
    CHECK_EQ(kernel_dns_pool_index(&large, &address, &index), 0);
    CHECK_EQ(index, 0x1ff);
    KernelNetAddress outside = ipv4(198, 20, 0, 1);
    CHECK_EQ(kernel_dns_pool_index(&large, &outside, &index), -1);
}

// ---- Rules and strategies ---------------------------------------------------------------------------

static const char *parse(const char *text, KernelDnsRules *rules, unsigned *line) {
    return kernel_dns_rules_parse(text, rules, line);
}

static void test_rules(void) {
    KernelDnsRules rules;
    unsigned line;
    CHECK(!parse("", &rules, &line));
    CHECK_EQ(rules.count, 0);
    CHECK(!parse("# only a comment\n\n ; ;", &rules, &line));
    CHECK_EQ(rules.count, 0);
    CHECK(!parse("ads.example nxdomain   # blocked\n"
                 "*.Tracker.example type=A,aaaa refuse; .corp.example remote:10.0.0.53/tcp\n"
                 "192.0.2.7 printer printer.lan\n"
                 "2001:db8::7 printer\n"
                 "type=MX nodata\n"
                 "fake-ip:198.18.0.0/16,fd00::/112",
                 &rules, &line));
    CHECK_EQ(rules.count, 7);
    CHECK(!strcmp(rules.rules[0].pattern, "ads.example") && !strcmp(rules.rules[0].strategy->keyword, "nxdomain"));
    CHECK(!strcmp(rules.rules[1].pattern, "*.tracker.example"));
    CHECK_EQ(rules.rules[1].type_count, 2);
    CHECK_EQ(rules.rules[1].types[1], KERNEL_DNS_AAAA);
    CHECK_EQ(rules.rules[2].params.server.port, 53);
    CHECK_EQ(rules.rules[2].params.transport, KERNEL_EGRESS_STREAM);
    CHECK(!strcmp(rules.rules[3].pattern, "printer") && rules.rules[3].hosts);
    CHECK_EQ(rules.rules[3].params.address_count, 2); // the second line adds to the first
    CHECK(!strcmp(rules.rules[4].pattern, "printer.lan"));
    CHECK(!strcmp(rules.rules[5].pattern, "") && rules.rules[5].types[0] == 15);
    CHECK(rules.needs_proxy && rules.needs_map);
    CHECK_EQ(rules.pools[0].prefix, 16);
    CHECK(rules.pools[1].configured && rules.pools[1].ipv6);

    // Matching: by name exactly, by suffix (the name itself and below it), by glob; by type; in
    // any case; the first rule wins.
    KernelDnsQuery query = {.type = KERNEL_DNS_A, .qclass = KERNEL_DNS_IN, .name = "ADS.example"};
    CHECK(kernel_dns_match(&rules, &query) == &rules.rules[0]);
    memcpy(query.name, "x.ads.example", 14);
    CHECK(!strcmp(kernel_dns_match(&rules, &query)->strategy->keyword, "fake-ip"));
    memcpy(query.name, "a.b.tracker.example", 20);
    CHECK(kernel_dns_match(&rules, &query) == &rules.rules[1]);
    query.type = TYPE_MX;
    CHECK(kernel_dns_match(&rules, &query) == &rules.rules[5]);
    query.type = KERNEL_DNS_A;
    memcpy(query.name, "corp.example", 13);
    CHECK(kernel_dns_match(&rules, &query) == &rules.rules[2]);
    memcpy(query.name, "xcorp.example", 14);
    CHECK(kernel_dns_match(&rules, &query) == &rules.rules[6]);
    kernel_dns_rules_free(&rules);

    // A glob with '?'; an exact name never matches by suffix.
    CHECK(!parse("host?.lan answer:192.0.2.1", &rules, &line));
    memcpy(query.name, "host1.lan", 10);
    CHECK(kernel_dns_match(&rules, &query) != NULL);
    memcpy(query.name, "host12.lan", 11);
    CHECK(kernel_dns_match(&rules, &query) == NULL);
    kernel_dns_rules_free(&rules);

    // What is wrong, and on which line.
    static const struct {
        const char *text;
        unsigned line;
    } bad[] = {
        {"example.test bogus", 1},
        {"ok.test nxdomain\n\nbad..name nxdomain", 3},
        {"a.test b.test nxdomain", 1},
        {"type=A type=MX nxdomain", 1},
        {"type=BOGUS nxdomain", 1},
        {"type= nxdomain", 1},
        {"nxdomain:x", 1},
        {"answer:300.1.1.1", 1},
        {"answer", 1},
        {"fake-ip:198.18.0.1/15", 1},           // host bits set
        {"fake-ip:198.18.0.0/31", 1},           // too small
        {"fake-ip:fd00::/64", 1},               // IPv6 first
        {"fake-ip:198.18.0.0/15; .x fake-ip:10.0.0.0/8", 1}, // pools differ
        {"remote:192.0.2.1/sctp", 1},
        {"direct:example.test", 1},
        {"remote:192.0.2.1:0", 1},
        {"alias:", 1},
        {"alias:a..b", 1},
        {"192.0.2.1", 1},
        {"192.0.2.1 .suffix", 1},
        {"192.0.2.1 *.glob", 1},
        {"ex ample.test", 1},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        const char *message = parse(bad[i].text, &rules, &line);
        CHECK(message != NULL);
        if (!message) fprintf(stderr, "    accepted: %s\n", bad[i].text);
        else CHECK_EQ(line, bad[i].line);
        CHECK_EQ(rules.count, 0);
    }
    // More than 16 addresses for one host.
    char hosts[1024] = "";
    for (int i = 0; i < 17; ++i) snprintf(hosts + strlen(hosts), sizeof(hosts) - strlen(hosts), "192.0.2.%d h\n", i);
    CHECK(parse(hosts, &rules, &line) != NULL);
    CHECK_EQ(line, 17);

    CHECK(!strcmp(kernel_dns_rules_file("rules:/etc/vmia/dns.rules"), "/etc/vmia/dns.rules"));
    CHECK(kernel_dns_rules_file(".test fake-ip") == NULL);
    CHECK(kernel_dns_rules_file(NULL) == NULL);
}

typedef struct {
    KernelDnsOutcome outcome;
    uint8_t reply[1024];
    KernelDnsRecord answers[8];
    size_t answer_count;
} Resolved;

// Applies `rules` to a query for name/type sent to 8.8.8.8 over `transport`, and reads the reply.
static void resolve(const KernelDnsRules *rules, const KernelDnsContext *context, const char *name, uint16_t type,
                    KernelEgressTransport transport, Resolved *out) {
    uint8_t message[512];
    size_t size = make_query(name, type, message);
    KernelNetEndpoint asked = server(8, 8, 8, 8, 53);
    memset(out, 0, sizeof(*out));
    kernel_dns_resolve(rules, context, message, size, &asked, transport, out->reply, sizeof(out->reply), &out->outcome);
    if (out->outcome.action != KERNEL_DNS_REPLY) return;
    size_t at = size;
    unsigned count = get16(out->reply + 6);
    for (unsigned i = 0; i < count && i < 8; ++i)
        if (!kernel_dns_read_record(out->reply, out->outcome.size, &at, &out->answers[out->answer_count])) ++out->answer_count;
}

static int rcode(const Resolved *resolved) { return resolved->reply[3] & 0xf; }

static void test_strategies(void) {
    KernelDnsRules rules;
    unsigned line;
    CHECK(!parse("fixed.test answer:192.0.2.1,2001:db8::1\n"
                 "empty.test nodata\n"
                 "gone.test nxdomain\n"
                 "no.test refuse\n"
                 "passed.test forward\n"
                 "proxied.test remote:192.0.2.53\n"
                 "proxied-tcp.test remote:/tcp\n"
                 "host.test direct:[2001:db8::53]:5353\n"
                 "www.test alias:cdn.test\n"
                 "cdn.test alias:edge.test\n"
                 "edge.test answer:192.0.2.9\n"
                 "loop1.test alias:loop2.test\n"
                 "loop2.test alias:loop1.test\n"
                 "far.test alias:passed.test\n"
                 ".fake fake-ip:198.18.0.0/24",
                 &rules, &line));
    KernelDnsPrivateMap private;
    KernelDnsContext context = {.map = kernel_dns_map_private(&private)};
    KernelDnsMapping pools = {.pools = {rules.pools[0], rules.pools[1]}};
    CHECK_EQ(context.map->apply(context.map, KERNEL_DNS_MAP_CONFIGURE, &pools), 0);
    Resolved r;

    // answer: the addresses of the type asked; any other type has no data.
    resolve(&rules, &context, "fixed.test", KERNEL_DNS_A, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK_EQ(r.outcome.action, KERNEL_DNS_REPLY);
    CHECK_EQ(rcode(&r), KERNEL_DNS_NOERROR);
    CHECK_EQ(r.answer_count, 1);
    CHECK(r.answers[0].type == KERNEL_DNS_A && r.answers[0].ttl == 300);
    resolve(&rules, &context, "FIXED.test", KERNEL_DNS_AAAA, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK(r.answer_count == 1 && r.answers[0].type == KERNEL_DNS_AAAA && r.answers[0].length == 16);
    resolve(&rules, &context, "fixed.test", KERNEL_DNS_ANY, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK_EQ(r.answer_count, 2);
    resolve(&rules, &context, "fixed.test", TYPE_MX, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK(rcode(&r) == KERNEL_DNS_NOERROR && r.answer_count == 0);
    resolve(&rules, &context, "empty.test", KERNEL_DNS_A, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK(r.outcome.action == KERNEL_DNS_REPLY && rcode(&r) == KERNEL_DNS_NOERROR && r.answer_count == 0);
    // nxdomain, refuse.
    resolve(&rules, &context, "gone.test", KERNEL_DNS_A, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK(r.outcome.action == KERNEL_DNS_REPLY && rcode(&r) == KERNEL_DNS_NXDOMAIN);
    CHECK(!strcmp(r.outcome.rule->strategy->keyword, "nxdomain"));
    resolve(&rules, &context, "no.test", KERNEL_DNS_A, KERNEL_EGRESS_STREAM, &r);
    CHECK(r.outcome.action == KERNEL_DNS_REPLY && rcode(&r) == KERNEL_DNS_REFUSED);
    // forward, and a name no rule matches: on as it is.
    resolve(&rules, &context, "passed.test", KERNEL_DNS_A, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK_EQ(r.outcome.action, KERNEL_DNS_PASS);
    resolve(&rules, &context, "elsewhere.example", KERNEL_DNS_A, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK(r.outcome.action == KERNEL_DNS_PASS && !r.outcome.rule);
    // remote: to the server named, through the proxy; without one, to the guest's own.
    resolve(&rules, &context, "proxied.test", KERNEL_DNS_A, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK_EQ(r.outcome.action, KERNEL_DNS_SEND);
    CHECK_EQ(r.outcome.via, KERNEL_DNS_VIA_PROXY);
    CHECK_EQ(r.outcome.transport, KERNEL_EGRESS_DATAGRAM);
    CHECK(!memcmp(r.outcome.server.address, "\xc0\x00\x02\x35", 4) && r.outcome.server.port == 53);
    resolve(&rules, &context, "proxied.test", KERNEL_DNS_A, KERNEL_EGRESS_STREAM, &r); // TCP stays TCP
    CHECK_EQ(r.outcome.transport, KERNEL_EGRESS_STREAM);
    resolve(&rules, &context, "proxied-tcp.test", KERNEL_DNS_A, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK(r.outcome.action == KERNEL_DNS_SEND && r.outcome.transport == KERNEL_EGRESS_STREAM);
    CHECK(!memcmp(r.outcome.server.address, "\x08\x08\x08\x08", 4));
    // direct: from the host.
    resolve(&rules, &context, "host.test", KERNEL_DNS_A, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK(r.outcome.action == KERNEL_DNS_SEND && r.outcome.via == KERNEL_DNS_VIA_DIRECT);
    CHECK(r.outcome.server.family == KERNEL_NET_INET6 && r.outcome.server.port == 5353);
    // alias: the other name's answer, behind a CNAME chain.
    resolve(&rules, &context, "www.test", KERNEL_DNS_A, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK_EQ(r.answer_count, 3);
    CHECK(r.answers[0].type == KERNEL_DNS_CNAME && !strcmp(r.answers[0].name, "www.test"));
    CHECK(r.answers[1].type == KERNEL_DNS_CNAME && !strcmp(r.answers[1].name, "cdn.test"));
    CHECK(r.answers[2].type == KERNEL_DNS_A && !strcmp(r.answers[2].name, "edge.test"));
    resolve(&rules, &context, "loop1.test", KERNEL_DNS_A, KERNEL_EGRESS_DATAGRAM, &r); // a loop ends
    CHECK(r.outcome.action == KERNEL_DNS_REPLY && rcode(&r) == KERNEL_DNS_SERVFAIL);
    resolve(&rules, &context, "far.test", KERNEL_DNS_A, KERNEL_EGRESS_DATAGRAM, &r); // to a forwarded name
    CHECK(r.outcome.action == KERNEL_DNS_REPLY && rcode(&r) == KERNEL_DNS_SERVFAIL);

    // fake-ip: one address per name, the same each time; AAAA has no data without an IPv6 pool.
    resolve(&rules, &context, "a.fake", KERNEL_DNS_A, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK(r.answer_count == 1 && r.answers[0].ttl == 60);
    uint8_t first[4];
    memcpy(first, r.reply + r.answers[0].data, 4);
    CHECK(!memcmp(first, "\xc6\x12\x00", 3));
    resolve(&rules, &context, "b.fake", KERNEL_DNS_A, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK(r.answer_count == 1 && memcmp(r.reply + r.answers[0].data, first, 4));
    resolve(&rules, &context, "A.FAKE", KERNEL_DNS_A, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK(r.answer_count == 1 && !memcmp(r.reply + r.answers[0].data, first, 4));
    resolve(&rules, &context, "a.fake", KERNEL_DNS_AAAA, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK(rcode(&r) == KERNEL_DNS_NOERROR && r.answer_count == 0);
    resolve(&rules, &context, "a.fake", TYPE_TXT, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK(rcode(&r) == KERNEL_DNS_NOERROR && r.answer_count == 0);
    // Without a table it cannot answer.
    KernelDnsContext none = {0};
    resolve(&rules, &none, "a.fake", KERNEL_DNS_A, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK_EQ(rcode(&r), KERNEL_DNS_SERVFAIL);

    // Messages the chain does not decide: a malformed query is answered FORMERR, a response
    // dropped, another class passed on.
    uint8_t message[512], reply[512];
    size_t size = make_query("fixed.test", KERNEL_DNS_A, message);
    KernelNetEndpoint asked = server(8, 8, 8, 8, 53);
    message[5] = 2;
    kernel_dns_resolve(&rules, &context, message, size, &asked, KERNEL_EGRESS_DATAGRAM, reply, sizeof(reply), &r.outcome);
    CHECK(r.outcome.action == KERNEL_DNS_REPLY && (reply[3] & 0xf) == KERNEL_DNS_FORMERR);
    message[5] = 1;
    message[2] |= 0x80;
    kernel_dns_resolve(&rules, &context, message, size, &asked, KERNEL_EGRESS_DATAGRAM, reply, sizeof(reply), &r.outcome);
    CHECK_EQ(r.outcome.action, KERNEL_DNS_DROP);
    message[2] &= 0x7f;
    message[size - 1] = 3; // CHAOS
    kernel_dns_resolve(&rules, &context, message, size, &asked, KERNEL_EGRESS_DATAGRAM, reply, sizeof(reply), &r.outcome);
    CHECK_EQ(r.outcome.action, KERNEL_DNS_PASS);
    kernel_dns_rules_free(&rules);

    // A UDP reply larger than the client takes is cut to the question, with TC; over TCP it is whole.
    // A name of 237 characters (four labels of 56, then .many.test): its question alone is 255
    // bytes, and 15 A records and one AAAA record make the reply 523.
    char name[240];
    memset(name, 'm', sizeof(name));
    for (size_t i = 56; i < 227; i += 57) name[i] = '.';
    memcpy(name + 227, ".many.test", 11);
    CHECK(!parse(".many.test answer:192.0.2.1,192.0.2.2,192.0.2.3,192.0.2.4,192.0.2.5,192.0.2.6,192.0.2.7,"
                 "192.0.2.8,192.0.2.9,192.0.2.10,192.0.2.11,192.0.2.12,192.0.2.13,192.0.2.14,192.0.2.15,2001:db8::1",
                 &rules, &line));
    resolve(&rules, &context, name, KERNEL_DNS_ANY, KERNEL_EGRESS_DATAGRAM, &r);
    CHECK(r.outcome.action == KERNEL_DNS_REPLY && r.outcome.size <= KERNEL_DNS_UDP_SIZE);
    CHECK((r.reply[2] & 0x02) && r.answer_count == 0);
    resolve(&rules, &context, name, KERNEL_DNS_ANY, KERNEL_EGRESS_STREAM, &r);
    CHECK(r.outcome.size > KERNEL_DNS_UDP_SIZE && !(r.reply[2] & 0x02));
    kernel_dns_rules_free(&rules);
}

// ---- The configured handler -----------------------------------------------------------------------

static struct {
    int count;
    KernelEgressAuditKind kind;
    char name[KERNEL_DNS_TEXT_MAX + 1];
    char decision[16];
    size_t address_count;
    int mapped;
} audited;

static void record(void *context, const KernelEgressAuditEvent *event) {
    (void)context;
    ++audited.count;
    audited.kind = event->kind;
    snprintf(audited.name, sizeof(audited.name), "%s", event->name ? event->name : "");
    snprintf(audited.decision, sizeof(audited.decision), "%s", event->decision);
    audited.address_count = event->address_count;
    audited.mapped = event->mapped != NULL;
}

static void test_handler(void) {
    KernelEgressConfig config;
    unsigned line;
    // fake-ip and remote need a proxy; rules alone make a handler, which passes the rest on.
    CHECK(!kernel_egress_parse("direct", &config));
    CHECK(kernel_egress_set_dns(&config, ".test fake-ip", &line) != NULL);
    CHECK(kernel_egress_set_dns(&config, "remote", &line) != NULL);
    CHECK(kernel_egress_set_dns(&config, "x.test nxdomain\ny.test bogus", &line) != NULL);
    CHECK_EQ(line, 2);
    CHECK(!kernel_egress_set_dns(&config, "", &line));
    CHECK(!kernel_egress_of(&config)); // as before: no handler at all
    CHECK(!kernel_egress_set_dns(&config, "blocked.test nxdomain; direct:192.0.2.53", &line));
    CHECK(!kernel_egress_attach(&config, NULL, NULL));
    const KernelEgress *egress = kernel_egress_of(&config);
    CHECK(egress && egress->dns_query);
    uint8_t message[512], reply[512];
    size_t size = make_query("blocked.test", KERNEL_DNS_A, message);
    KernelEgressDns dns = {.transport = KERNEL_EGRESS_DATAGRAM, .server = server(8, 8, 8, 8, 53), .answer = reply,
                           .capacity = sizeof(reply)};
    CHECK_EQ(egress->dns_query(egress, message, size, &dns), KERNEL_EGRESS_DNS_ANSWER);
    CHECK_EQ(reply[3] & 0xf, KERNEL_DNS_NXDOMAIN);
    size = make_query("other.test", KERNEL_DNS_A, message);
    dns.server = server(8, 8, 8, 8, 53);
    CHECK_EQ(egress->dns_query(egress, message, size, &dns), KERNEL_EGRESS_DNS_FORWARD);
    CHECK_EQ(dns.route.action, KERNEL_EGRESS_DIRECT);
    CHECK(!memcmp(dns.server.address, "\xc0\x00\x02\x35", 4));
    // Other traffic goes directly, as the egress setting says.
    KernelNetEndpoint destination = server(192, 0, 2, 1, 80);
    KernelEgressRoute route;
    egress->route(egress, KERNEL_EGRESS_STREAM, &destination, &route);
    CHECK_EQ(route.action, KERNEL_EGRESS_DIRECT);
    kernel_egress_release(&config);

    // fake-ip through a proxy: the instance's table, set to the rules' pools; a connection to a
    // fake address goes to the proxy with the name; an address of the pool no name has, nowhere.
    CHECK(!kernel_egress_parse("socks5://127.0.0.1:1080", &config));
    config.audit = (KernelEgressAudit){.record = record};
    CHECK(!kernel_egress_set_dns(&config, ".test fake-ip; .remote remote:192.0.2.53/tcp", &line));
    CHECK(kernel_egress_attach(&config, NULL, NULL) != NULL);
    KernelDnsPrivateMap private;
    const KernelDnsMapAccess *map = kernel_dns_map_private(&private);
    KernelDnsMapping other = {.pools = {pool(ipv4(10, 0, 0, 0), 8)}};
    CHECK_EQ(map->apply(map, KERNEL_DNS_MAP_CONFIGURE, &other), 0);
    CHECK(kernel_egress_attach(&config, map, NULL) != NULL); // a table another setting set up
    map = kernel_dns_map_private(&private);
    CHECK(!kernel_egress_attach(&config, map, NULL));
    egress = kernel_egress_of(&config);
    size = make_query("example.test", KERNEL_DNS_A, message);
    dns = (KernelEgressDns){.transport = KERNEL_EGRESS_DATAGRAM, .server = server(8, 8, 8, 8, 53), .answer = reply,
                            .capacity = sizeof(reply)};
    audited.count = 0;
    CHECK_EQ(egress->dns_query(egress, message, size, &dns), KERNEL_EGRESS_DNS_ANSWER);
    CHECK(audited.count == 1 && audited.kind == KERNEL_EGRESS_AUDIT_DNS && !strcmp(audited.name, "example.test"));
    CHECK(!strcmp(audited.decision, "fake-ip") && audited.address_count == 1 && !audited.mapped);
    KernelNetEndpoint fake = {.family = KERNEL_NET_INET, .port = 443};
    memcpy(fake.address, reply + dns.size - 4, 4);
    CHECK(!memcmp(fake.address, "\xc6\x12", 2) || !memcmp(fake.address, "\xc6\x13", 2));
    destination = fake;
    egress->route(egress, KERNEL_EGRESS_STREAM, &destination, &route);
    CHECK_EQ(route.action, KERNEL_EGRESS_PROXY);
    CHECK_EQ(destination.family, KERNEL_NET_NAME);
    CHECK(!strcmp(destination.name, "example.test") && destination.port == 443);
    CHECK(audited.count == 2 && audited.kind == KERNEL_EGRESS_AUDIT_ROUTE && !strcmp(audited.name, "example.test"));
    destination = fake;
    destination.address[3] ^= 0x40; // an address of the pool that no name has
    egress->route(egress, KERNEL_EGRESS_STREAM, &destination, &route);
    CHECK(route.action == KERNEL_EGRESS_REFUSE && route.error == LINUX_EHOSTUNREACH);
    destination = server(192, 0, 2, 1, 80); // any other address, as before
    egress->route(egress, KERNEL_EGRESS_STREAM, &destination, &route);
    CHECK(route.action == KERNEL_EGRESS_PROXY && destination.family == KERNEL_NET_INET);
    // remote: through the proxy, to the server the rule names.
    size = make_query("a.remote", KERNEL_DNS_A, message);
    dns = (KernelEgressDns){.transport = KERNEL_EGRESS_DATAGRAM, .server = server(8, 8, 8, 8, 53), .answer = reply,
                            .capacity = sizeof(reply)};
    CHECK_EQ(egress->dns_query(egress, message, size, &dns), KERNEL_EGRESS_DNS_FORWARD);
    CHECK(dns.route.action == KERNEL_EGRESS_PROXY && dns.route.proxy == &config.proxy);
    CHECK(dns.transport == KERNEL_EGRESS_STREAM && dns.server.address[3] == 53);
    CHECK(audited.mapped && !strcmp(audited.decision, "remote"));
    // Not a query at all: dropped, without an audit record.
    audited.count = 0;
    CHECK_EQ(egress->dns_query(egress, message, 5, &dns), KERNEL_EGRESS_DNS_DROP);
    CHECK_EQ(audited.count, 0);
    kernel_egress_release(&config);

    // A Wisp relay's default: real answers over the relay's TCP to 8.8.8.8, and no AAAA records, so
    // a guest connects over IPv4 only (the Cloudflare relay reaches no IPv6 address).
    CHECK(!kernel_egress_parse("wss://relay.test/", &config));
    CHECK(!kernel_egress_set_dns(&config, NULL, &line));
    CHECK(!kernel_egress_attach(&config, NULL));
    egress = kernel_egress_of(&config);
    size = make_query("example.test", KERNEL_DNS_AAAA, message);
    dns = (KernelEgressDns){.transport = KERNEL_EGRESS_DATAGRAM, .server = server(10, 0, 2, 3, 53), .answer = reply,
                            .capacity = sizeof(reply)};
    CHECK_EQ(egress->dns_query(egress, message, size, &dns), KERNEL_EGRESS_DNS_ANSWER);
    CHECK_EQ(reply[3] & 0xf, 0);                  // NOERROR
    CHECK(reply[6] == 0 && reply[7] == 0);        // no answer records
    size = make_query("example.test", KERNEL_DNS_A, message);
    dns = (KernelEgressDns){.transport = KERNEL_EGRESS_DATAGRAM, .server = server(10, 0, 2, 3, 53), .answer = reply,
                            .capacity = sizeof(reply)};
    CHECK_EQ(egress->dns_query(egress, message, size, &dns), KERNEL_EGRESS_DNS_FORWARD);
    CHECK(dns.route.action == KERNEL_EGRESS_PROXY && dns.transport == KERNEL_EGRESS_STREAM);
    CHECK(!memcmp(dns.server.address, "\x08\x08\x08\x08", 4) && dns.server.port == 53);
    kernel_egress_release(&config);

    // The endpoints of the rules and of the egress setting.
    KernelNetEndpoint endpoint;
    CHECK(!kernel_net_parse_endpoint("192.0.2.1", 9, 53, &endpoint) && endpoint.port == 53);
    CHECK(!kernel_net_parse_endpoint("192.0.2.1:5353", 14, 53, &endpoint) && endpoint.port == 5353);
    CHECK(!kernel_net_parse_endpoint("[::1]", 5, 53, &endpoint) && endpoint.family == KERNEL_NET_INET6);
    CHECK(!kernel_net_parse_endpoint("[::1]:1", 7, 0, &endpoint) && endpoint.port == 1);
    CHECK(kernel_net_parse_endpoint("192.0.2.1", 9, 0, &endpoint) != 0); // a port is required
    CHECK(kernel_net_parse_endpoint("::1", 3, 53, &endpoint) != 0);       // IPv6 in brackets
    CHECK(kernel_net_parse_endpoint("192.0.2.1:", 10, 53, &endpoint) != 0);
    CHECK(kernel_net_parse_endpoint("name.test:53", 12, 53, &endpoint) != 0);
}

int main(void) {
    test_names();
    test_parse_query();
    test_encode();
    test_map();
    test_rules();
    test_strategies();
    test_handler();
    return check_result();
}
