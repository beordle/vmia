// Unit tests for portable Darwin compatibility semantics in runtime/core/:
//   - Guarded file descriptors (guest_fd_change_guard, guest_fd_replace)
//   - NET_RT_IFLIST / NET_RT_IFLIST2 routing table serialization (darwin_device_iflist)
//   - Built-in portable mini mDNSResponder IPC (darwin_mdns_connect)

#include "check.h"
#include "instance.h"
#include "core/fd/fd_table.h"
#include "core/fd/files.h"
#include "core/linux_errno.h"
#include "abi/darwin/wire.h"
#include "core/task/darwin_cfprefsd.h"
#include "core/task/darwin_configd.h"
#include "core/task/darwin_devices.h"
#include "core/task/darwin_dnssd.h"
#include "core/task/darwin_libinfo.h"
#include "core/task/darwin_lsd.h"
#include "core/task/darwin_mdns.h"
#include "core/task/darwin_necp.h"
#include "core/task/darwin_xpc.h"

#include <stdint.h>
#include <string.h>

static int dummy_closes;

static void dummy_close(GuestFdResource resource) {
    (void)resource;
    ++dummy_closes;
}

static GuestFdResource dummy_resource(uintptr_t tag) {
    return (GuestFdResource){.kind = GUEST_FILE_KERNEL, .handle = tag, .close = dummy_close};
}

static uint16_t read_u16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint16_t read_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void write_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static void write_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void test_guarded_fd_and_replace(void) {
    GuestFdTable table;
    guest_fd_table_init(&table);
    dummy_closes = 0;

    int fd = guest_fd_add(&table, dummy_resource(10), 0);
    CHECK(fd >= 0);

    // Apply initial guard (change_fdguard_np with old=NULL, new!=NULL).
    const uint64_t g1 = 0x1122334455667788ULL;
    const uint64_t g2 = 0x8877665544332211ULL;
    unsigned f1 = GUEST_FD_GUARD_CLOSE | GUEST_FD_GUARD_DUP;
    CHECK_EQ(guest_fd_change_guard(&table, fd, 0, 0, 0, 1, g1, f1, 0, NULL), 0);

    GuestFileDescription *file = guest_fd_file(&table, fd);
    CHECK(file != NULL);
    CHECK_EQ(guest_file_guard(file), g1);
    CHECK_EQ(guest_file_guard_flags(file), f1);

    // Mismatched old guard or missing old guard must fail with -EPERM.
    CHECK_EQ(guest_fd_change_guard(&table, fd, 0, 0, 0, 1, g2, f1, 0, NULL), -LINUX_EPERM);
    CHECK_EQ(guest_fd_change_guard(&table, fd, 1, g1 + 1, f1, 1, g2, f1, 0, NULL), -LINUX_EPERM);
    CHECK_EQ(guest_fd_change_guard(&table, fd, 1, g1, GUEST_FD_GUARD_CLOSE, 1, g2, f1, 0, NULL), -LINUX_EPERM);

    // Matching old guard updates guard and optionally fdflags.
    int fdflags = GUEST_FD_CLOEXEC;
    CHECK_EQ(guest_fd_change_guard(&table, fd, 1, g1, f1, 1, g2, GUEST_FD_GUARD_CLOSE, 1, &fdflags), 0);
    CHECK_EQ(guest_file_guard(file), g2);
    CHECK_EQ(guest_file_guard_flags(file), GUEST_FD_GUARD_CLOSE);
    CHECK_EQ(guest_fd_get_flags(&table, fd), GUEST_FD_CLOEXEC);

    // Unguarding with matching old guard clears guard state.
    CHECK_EQ(guest_fd_change_guard(&table, fd, 1, g2, GUEST_FD_GUARD_CLOSE, 0, 0, 0, 0, NULL), 0);
    CHECK_EQ(guest_file_guard(file), 0);
    CHECK_EQ(guest_file_guard_flags(file), 0);

    // Replace descriptor in place: old resource is closed, new resource occupies same fd.
    CHECK_EQ(guest_fd_replace(&table, fd, dummy_resource(20)), 0);
    CHECK_EQ(dummy_closes, 1);
    const GuestFdResource *cur = guest_fd_get(&table, fd);
    CHECK(cur != NULL && cur->handle == 20);

    // Replacing a closed/invalid fd returns -EBADF and closes the passed resource.
    CHECK_EQ(guest_fd_replace(&table, fd + 5, dummy_resource(30)), -LINUX_EBADF);
    CHECK_EQ(dummy_closes, 2);

    guest_fd_table_close_all(&table);
    CHECK_EQ(dummy_closes, 3);
}

static void check_iflist_walk(const uint8_t *buf, size_t len, uint8_t expected_iftype, size_t min_ifhdr) {
    size_t off = 0;
    int if_count = 0;
    int addr_count = 0;
    while (off < len) {
        CHECK(off + 4 <= len);
        uint16_t msglen = read_u16_le(buf + off);
        uint8_t version = buf[off + 2];
        uint8_t type = buf[off + 3];
        CHECK(msglen >= 4);
        CHECK(off + msglen <= len);
        CHECK_EQ(version, 5); // RTM_VERSION
        if (type == expected_iftype) {
            CHECK(msglen >= min_ifhdr);
            ++if_count;
        } else {
            CHECK_EQ(type, 0x0c); // RTM_NEWADDR
            ++addr_count;
        }
        off += msglen;
    }
    CHECK_EQ(off, len);
    CHECK(if_count >= 2);   // lo0 + en0
    CHECK(addr_count >= 2); // at least IPv4 addresses
}

static void test_darwin_iflist(void) {
    uint8_t buf[DARWIN_IFLIST_PER_INTERFACE * 4];

    // NET_RT_IFLIST (v2 = 0): if_msghdr is 112 bytes + sockaddr_dl.
    memset(buf, 0xaa, sizeof(buf));
    size_t written_v1 = darwin_device_iflist(NULL, 0, 0, 0, buf);
    CHECK(written_v1 > 0 && written_v1 <= sizeof(buf));
    check_iflist_walk(buf, written_v1, 0x0e /* RTM_IFINFO */, 112);

    // NET_RT_IFLIST2 (v2 = 1): if_msghdr2 is 160 bytes + sockaddr_dl.
    memset(buf, 0xbb, sizeof(buf));
    size_t written_v2 = darwin_device_iflist(NULL, 0, 0, 1, buf);
    CHECK(written_v2 > written_v1 && written_v2 <= sizeof(buf));
    check_iflist_walk(buf, written_v2, 0x12 /* RTM_IFINFO2 */, 160);

    // Single-interface filter (index = 1 -> lo0 only).
    size_t lo_only = darwin_device_iflist(NULL, 0, 1, 0, buf);
    CHECK(lo_only > 0 && lo_only < written_v1);
}

static void test_darwin_mdns_ipc(void) {
    TestInstance inst;
    test_instance_start(&inst, 100);

    GuestFdTable table;
    guest_fd_table_init(&table);
    KernelFiles files = {.table = &table};
    inst.process.files = &files;

    // Invalid fd must fail cleanly without leaking DarwinMdnsConn.
    CHECK_EQ(darwin_mdns_connect(&inst.task, 42), -LINUX_EBADF);

    int fd = guest_fd_add(&table, dummy_resource(99), 0);
    CHECK(fd >= 0);
    CHECK_EQ(darwin_mdns_connect(&inst.task, fd), 0);

    const GuestFdResource *res = guest_fd_get(&table, fd);
    CHECK(res != NULL && res->ops != NULL && res->ops->write != NULL && res->ops->read != NULL);

    // 1. connection_request (op = 1) -> 4-byte status 0.
    uint8_t req[128];
    memset(req, 0, sizeof(req));
    write_be32(req + 0, 1);  // version
    write_be32(req + 4, 0);  // datalen
    write_be32(req + 12, 1); // MDNS_OP_CONNECTION
    CHECK_EQ(res->ops->write(res->metadata, req, 28, 0), 28);

    uint8_t rsp[512];
    CHECK_EQ(res->ops->read(res->metadata, rsp, 4, 0), 4);
    CHECK_EQ(read_be32(rsp), 0);

    // 2. addrinfo_request (op = 16) for literal IPv4 "127.0.0.1" (fully offline).
    // Payload: flags(4) + interfaceIndex(4) + protocol(4) + hostname\0
    const char *host = "127.0.0.1";
    size_t hlen = strlen(host) + 1;
    uint32_t datalen = (uint32_t)(12 + hlen);
    memset(req, 0, sizeof(req));
    write_be32(req + 0, 1);
    write_be32(req + 4, datalen);
    write_be32(req + 12, 16); // MDNS_OP_ADDRINFO
    write_be32(req + 16, 0x12345678u);
    write_be32(req + 28, 0); // flags
    write_be32(req + 32, 0); // interfaceIndex
    write_be32(req + 36, 1); // kDNSServiceProtocol_IPv4
    memcpy(req + 40, host, hlen);
    CHECK_EQ(res->ops->write(res->metadata, req, 28 + datalen, 0), (int64_t)(28 + datalen));

    // Read reply message directly (status 0 is sent on the error-socket in dnssd_ipc).
    int64_t n = res->ops->read(res->metadata, rsp, sizeof(rsp), 0);
    CHECK(n > 28);
    CHECK_EQ(read_be32(rsp + 0), 1);  // version
    CHECK_EQ(read_be32(rsp + 12), 72); // MDNS_REPLY_ADDRINFO
    CHECK_EQ(read_be32(rsp + 16), 0x12345678u);
    // Body: flags(4), iface(4), err(4), "127.0.0.1.\0"(11), rrtype(2), rrclass(2), rdlen(2), ip(4), ttl(4)
    CHECK_EQ(read_be32(rsp + 28), 2u); // MDNS_FLAG_ADD
    CHECK_EQ(read_be32(rsp + 36), 0u); // kDNSServiceErr_NoError
    size_t name_off = 40;
    CHECK(strcmp((const char *)(rsp + name_off), "127.0.0.1.") == 0);
    size_t rr_off = name_off + strlen("127.0.0.1.") + 1;
    CHECK_EQ(read_be16(rsp + rr_off), 1);     // A
    CHECK_EQ(read_be16(rsp + rr_off + 2), 1); // IN
    CHECK_EQ(read_be16(rsp + rr_off + 4), 4); // rdlen
    CHECK_EQ(rsp[rr_off + 6], 127);
    CHECK_EQ(rsp[rr_off + 7], 0);
    CHECK_EQ(rsp[rr_off + 8], 0);
    CHECK_EQ(rsp[rr_off + 9], 1);

    // 3. query_request (op = 8) for literal IPv4 "10.0.0.1" (offline A query).
    const char *qhost = "10.0.0.1";
    size_t qhlen = strlen(qhost) + 1;
    uint32_t qdatalen = (uint32_t)(8 + qhlen + 4);
    memset(req, 0, sizeof(req));
    write_be32(req + 0, 1);
    write_be32(req + 4, qdatalen);
    write_be32(req + 12, 8); // MDNS_OP_QUERY
    write_be32(req + 28, 0); // flags
    write_be32(req + 32, 0); // iface
    memcpy(req + 36, qhost, qhlen);
    write_be16(req + 36 + qhlen, 1);     // A
    write_be16(req + 36 + qhlen + 2, 1); // IN
    CHECK_EQ(res->ops->write(res->metadata, req, 28 + qdatalen, 0), (int64_t)(28 + qdatalen));
    n = res->ops->read(res->metadata, rsp, sizeof(rsp), 0);
    CHECK(n > 28);
    CHECK_EQ(read_be32(rsp + 12), 68); // MDNS_REPLY_QUERY

    // 4. cancel_request (op = 63) + clean close (zero ASan leaks).
    memset(req, 0, sizeof(req));
    write_be32(req + 0, 1);
    write_be32(req + 4, 0);
    write_be32(req + 12, 63); // MDNS_OP_CANCEL
    CHECK_EQ(res->ops->write(res->metadata, req, 28, 0), 28);

    guest_fd_table_close_all(&table);
}

static void test_darwin_configd(void) {
    size_t len = 0;
    const char *ipv4 = darwin_configd_lookup_key("State:/Network/Global/IPv4", 26, &len);
    CHECK(ipv4 && len > 0 && strstr(ipv4, "PrimaryInterface") && strstr(ipv4, "en0"));
    const char *dns = darwin_configd_lookup_key("State:/Network/Global/DNS\0", 26, &len);
    CHECK(dns && len > 0 && strstr(dns, "ServerAddresses"));
    const char *proxies = darwin_configd_lookup_key("State:/Network/Global/Proxies", 29, &len);
    CHECK(proxies && len > 0 && strstr(proxies, "HTTPEnable"));
    CHECK(!darwin_configd_lookup_key("State:/Network/Unknown", 22, &len));
    CHECK_EQ(len, 0);

    unsigned char buf[72];
    size_t n = darwin_configd_open_reply(buf, 0x111, 0x222, DARWIN_SC_STATUS_OK);
    CHECK_EQ(n, 60);
    DarwinMachHeader hdr;
    memcpy(&hdr, buf, sizeof(hdr));
    CHECK_EQ(hdr.id, DARWIN_CONFIGD_OPEN + 100);
    CHECK_EQ(hdr.size, 52);
    CHECK_EQ(hdr.local_port, 0x111);
    CHECK(hdr.bits & 0x80000000u);
    DarwinMachPortDescriptor pd;
    memcpy(&pd, buf + 28, sizeof(pd));
    CHECK_EQ(pd.name, 0x222);
    CHECK_EQ(pd.disposition, 17);

    n = darwin_configd_simple_reply(buf, 0x111, DARWIN_CONFIGD_NOTIFY_SET, 0, DARWIN_SC_STATUS_OK);
    CHECK_EQ(n, 48);
    memcpy(&hdr, buf, sizeof(hdr));
    CHECK_EQ(hdr.id, DARWIN_CONFIGD_NOTIFY_SET + 100);
    CHECK_EQ(hdr.size, 40);

    n = darwin_configd_ool_reply(buf, 0x111, DARWIN_CONFIGD_GET, 1, 0x70001000ULL, 128, DARWIN_SC_STATUS_OK);
    CHECK_EQ(n, 72);
    memcpy(&hdr, buf, sizeof(hdr));
    CHECK_EQ(hdr.id, DARWIN_CONFIGD_GET + 100);
    CHECK_EQ(hdr.size, 64);
    DarwinMachOolDescriptor ool;
    memcpy(&ool, buf + 28, sizeof(ool));
    CHECK_EQ(ool.address, 0x70001000ULL);
    CHECK_EQ(ool.size, 128);
    CHECK_EQ(ool.type, 1);
    uint32_t data_cnt = 0;
    memcpy(&data_cnt, buf + 52, sizeof(data_cnt));
    CHECK_EQ(data_cnt, 128);
}

static void test_darwin_necp(void) {
    GuestFdTable table;
    guest_fd_table_init(&table);
    KernelFiles files = {.table = &table};
    int fd = darwin_necp_open(&files, 1);
    CHECK(fd >= 0);
    CHECK_EQ(darwin_necp_check_fd(&files, fd), 0);
    CHECK_EQ(darwin_necp_check_fd(&files, fd + 1), -LINUX_EBADF);

    uint8_t id1[16] = {0}, id2[16] = {0};
    const GuestFdResource *necp_res = guest_fd_get(&table, fd);
    CHECK(necp_res && necp_res->ops && necp_res->ops->poll_mask);
    CHECK_EQ(necp_res->ops->poll_mask(necp_res->metadata), 0u);
    darwin_necp_add_client(&files, fd, id1);
    CHECK(id1[0] == 0x56 && id1[15] == 1);
    CHECK_EQ(necp_res->ops->poll_mask(necp_res->metadata), 0x001u); // GUEST_EVENT_IN
    CHECK_EQ(darwin_necp_pop_update(&files, fd, id2), 1);
    CHECK(!memcmp(id1, id2, sizeof(id1)));
    // Second pop drains cleanly (0 updates left, poll_mask clears to 0).
    CHECK_EQ(darwin_necp_pop_update(&files, fd, id2), 0);
    CHECK_EQ(necp_res->ops->poll_mask(necp_res->metadata), 0u);

    unsigned char buf[128];
    size_t n = darwin_necp_build_result(id1, 1, buf, sizeof(buf));
    CHECK_EQ(n, 91);
    CHECK_EQ(buf[0], 0x07); // NECP_CLIENT_RESULT_FLAGS
    CHECK_EQ(buf[9], 0x01); // NECP_CLIENT_RESULT_CLIENT_ID
    CHECK(!memcmp(buf + 14, id1, 16));
    CHECK_EQ(buf[66], 0x06); // NECP_CLIENT_RESULT_NETAGENT (DNSAgent)

    // Verify COPY_AGENT for the advertised DNS netagent UUID.
    uint8_t ag_uuid[16];
    memcpy(ag_uuid, buf + 66 + 5 + 4, sizeof(ag_uuid));
    unsigned char ag[512];
    size_t agn = darwin_necp_build_dns_agent(ag_uuid, ag, sizeof(ag));
    CHECK_EQ(agn, 309);
    CHECK(!strcmp((const char *)(ag + 16), "SystemConfig"));
    CHECK(!strcmp((const char *)(ag + 48), "DNSAgent"));
    CHECK(!memcmp(ag + 216, "bplist00", 8));
    uint8_t wrong_uuid[16] = {0};
    CHECK_EQ(darwin_necp_build_dns_agent(wrong_uuid, ag, sizeof(ag)), 0);

    CHECK_EQ(darwin_necp_build_result(id1, 0, buf, sizeof(buf)), 66);

    size_t ifn = darwin_necp_build_interface(2, buf, sizeof(buf));
    CHECK_EQ(ifn, 116);
    CHECK(!strcmp((const char *)buf, "en0"));

    guest_fd_table_close_all(&table);
}

static void put_le32(unsigned char *p, uint32_t v) { memcpy(p, &v, 4); }
static void put_le64(unsigned char *p, uint64_t v) { memcpy(p, &v, 8); }

static size_t append_xpc_key(unsigned char *buf, size_t pos, const char *key) {
    size_t len = strlen(key) + 1;
    size_t pad = (len + 3u) & ~(size_t)3u;
    memset(buf + pos, 0, pad);
    memcpy(buf + pos, key, len);
    return pos + pad;
}

static size_t append_xpc_str(unsigned char *buf, size_t pos, const char *s) {
    size_t len = strlen(s) + 1;
    size_t pad = (len + 3u) & ~(size_t)3u;
    put_le32(buf + pos, 0x9000u);
    put_le32(buf + pos + 4, (uint32_t)len);
    memset(buf + pos + 8, 0, pad);
    memcpy(buf + pos + 8, s, len);
    return pos + 8 + pad;
}

static void test_darwin_dnssd(void) {
    // Build a synthetic @XPC v5 getaddrinfo request matching libdns_services.dylib.
    unsigned char req_buf[512];
    size_t p = 0;
    put_le32(req_buf + p, 0x40585043u); p += 4; // "@XPC"
    put_le32(req_buf + p, 5u); p += 4;          // version 5
    put_le32(req_buf + p, 0xf000u); p += 4;     // dictionary
    size_t root_sz_off = p; p += 4;
    put_le32(req_buf + p, 3u); p += 4;          // 3 entries: command, id, params

    p = append_xpc_key(req_buf, p, "command");
    p = append_xpc_str(req_buf, p, "getaddrinfo");

    p = append_xpc_key(req_buf, p, "id");
    put_le32(req_buf + p, 0x4000u); p += 4;
    put_le64(req_buf + p, 7u); p += 8;

    p = append_xpc_key(req_buf, p, "params");
    put_le32(req_buf + p, 0xf000u); p += 4;
    size_t params_sz_off = p; p += 4;
    put_le32(req_buf + p, 4u); p += 4;          // use_failover, hostname, protocols, service_scheme
    p = append_xpc_key(req_buf, p, "use_failover");
    put_le32(req_buf + p, 0x2000u); p += 4;     // bool
    put_le32(req_buf + p, 1u); p += 4;
    p = append_xpc_key(req_buf, p, "hostname");
    p = append_xpc_str(req_buf, p, "localhost");
    p = append_xpc_key(req_buf, p, "protocols");
    put_le32(req_buf + p, 0x4000u); p += 4;
    put_le64(req_buf + p, 0u); p += 8;
    p = append_xpc_key(req_buf, p, "service_scheme");
    p = append_xpc_str(req_buf, p, "_443._https");

    put_le32(req_buf + params_sz_off, (uint32_t)(p - (params_sz_off + 4)));
    put_le32(req_buf + root_sz_off, (uint32_t)(p - (root_sz_off + 4)));

    DarwinDnssdRequest req;
    CHECK(darwin_dnssd_parse_request(req_buf, p, &req));
    CHECK_EQ(req.command, DARWIN_DNSSD_CMD_GETADDRINFO);
    CHECK_EQ(req.id, 7u);
    CHECK(!strcmp(req.hostname, "localhost"));
    CHECK_EQ(req.protocols, 0u);
    CHECK_EQ(req.has_service_scheme, 1);

    // Build positive A + AAAA response (with negative HTTPS record for service_scheme).
    DarwinDnsRecord recs[2] = {
        {.type = 28, .rdlen = 16, .ttl = 300, .rdata = {[15] = 1}},
        {.type = 1, .rdlen = 4, .ttl = 300, .rdata = {127, 0, 0, 1}},
    };
    unsigned char rsp_buf[2048];
    size_t rn = darwin_dnssd_build_response(&req, recs, 2, rsp_buf, sizeof(rsp_buf));
    CHECK(rn > 64 && (rn & 3u) == 0);
    uint32_t magic = 0, ver = 0, rtype = 0, rbody = 0;
    memcpy(&magic, rsp_buf, 4);
    memcpy(&ver, rsp_buf + 4, 4);
    memcpy(&rtype, rsp_buf + 8, 4);
    memcpy(&rbody, rsp_buf + 12, 4);
    CHECK_EQ(magic, 0x40585043u);
    CHECK_EQ(ver, 5u);
    CHECK_EQ(rtype, 0xf000u);
    CHECK_EQ(rbody, rn - 16);

    // Negative response (count == 0) must also serialize cleanly.
    size_t neg_n = darwin_dnssd_build_response(&req, NULL, 0, rsp_buf, sizeof(rsp_buf));
    CHECK(neg_n > 64 && (neg_n & 3u) == 0);

    // Reject truncated input.
    CHECK(!darwin_dnssd_parse_request(req_buf, 12, &req));
}

static size_t build_cfprefsd_domain_req(unsigned char *buf, size_t cap,
                                        const char *domain, const char *key,
                                        const char *val, int delete_key) {
    DarwinXpcWriter w = {.buf = buf, .cap = cap};
    darwin_xpc_write_header(&w);
    uint32_t cnt = key ? 4u : 2u;
    size_t root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, cnt);
    darwin_xpc_write_kv_u64(&w, "CFPreferencesOperation", 1u);
    darwin_xpc_write_kv_str(&w, "CFPreferencesDomain", domain);
    if (key) {
        darwin_xpc_write_kv_str(&w, "Key", key);
        if (delete_key) {
            darwin_xpc_write_key(&w, "Value");
            darwin_xpc_write_null(&w);
        } else {
            darwin_xpc_write_kv_str(&w, "Value", val ? val : "");
        }
    }
    darwin_xpc_end_container(&w, root, cnt);
    return w.overflow ? 0 : w.pos;
}

static void test_darwin_xpc_and_cfprefsd(void) {
    // Verify DarwinXpcWriter + reader round-trip and malformed truncation checks.
    unsigned char xpc[1024];
    DarwinXpcWriter w = {.buf = xpc, .cap = sizeof(xpc)};
    darwin_xpc_write_header(&w);
    size_t root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 4u);
    darwin_xpc_write_kv_str(&w, "str", "hello");
    darwin_xpc_write_kv_bool(&w, "flag", 1);
    darwin_xpc_write_kv_u64(&w, "num", 42u);
    darwin_xpc_write_key(&w, "arr");
    size_t arr = darwin_xpc_begin_container(&w, DARWIN_XPC_ARRAY, 1u);
    darwin_xpc_write_u32(&w, DARWIN_XPC_NULL);
    darwin_xpc_end_container(&w, arr, 1u);
    darwin_xpc_end_container(&w, root, 4u);
    CHECK(!w.overflow && w.pos > 16);

    uint32_t cnt = 0;
    size_t pos = 0, end = 0;
    CHECK(darwin_xpc_begin_read_root(xpc, w.pos, &cnt, &pos, &end));
    CHECK_EQ(cnt, 4u);
    char sbuf[32] = {0};
    int bval = 0;
    uint64_t uval = 0;
    CHECK(!strcmp(darwin_xpc_read_key(xpc, end, &pos), "str"));
    CHECK(darwin_xpc_read_string(xpc, end, &pos, sbuf, sizeof(sbuf)));
    CHECK(!strcmp(sbuf, "hello"));
    CHECK(!strcmp(darwin_xpc_read_key(xpc, end, &pos), "flag"));
    CHECK(darwin_xpc_read_bool(xpc, end, &pos, &bval) && bval == 1);
    CHECK(!strcmp(darwin_xpc_read_key(xpc, end, &pos), "num"));
    CHECK(darwin_xpc_read_u64(xpc, end, &pos, &uval) && uval == 42u);
    CHECK(!strcmp(darwin_xpc_read_key(xpc, end, &pos), "arr"));
    CHECK(darwin_xpc_skip_value(xpc, end, &pos, 0) && pos == end);
    CHECK(!darwin_xpc_begin_read_root(xpc, 12, &cnt, &pos, &end));

    // Built-in cfprefsd: write -> read XML plist -> delete -> batch op=5.
    DarwinCfprefsdState *cf = darwin_cfprefsd_create();
    CHECK(cf != NULL);

    unsigned char req[1024], rsp[4096];
    size_t rlen = build_cfprefsd_domain_req(req, sizeof(req), "com.example.test", "theme", "dark&<1>", 0);
    CHECK(rlen > 0);
    size_t rn = darwin_cfprefsd_handle_xpc(cf, NULL, NULL, 0, req, rlen, rsp, sizeof(rsp));
    CHECK(rn > 16);

    rlen = build_cfprefsd_domain_req(req, sizeof(req), "com.example.test", NULL, NULL, 0);
    rn = darwin_cfprefsd_handle_xpc(cf, NULL, NULL, 0, req, rlen, rsp, sizeof(rsp));
    CHECK(rn > 16);
    CHECK(darwin_xpc_begin_read_root(rsp, rn, &cnt, &pos, &end));
    int saw_xml = 0;
    for (uint32_t i = 0; i < cnt && pos < end; ++i) {
        const char *k = darwin_xpc_read_key(rsp, end, &pos);
        CHECK(k != NULL);
        if (!strcmp(k, "CFPreferencesPropertyList") && pos + 8 <= end &&
            darwin_xpc_rd_u32(rsp + pos) == DARWIN_XPC_DATA) {
            uint32_t dlen = darwin_xpc_rd_u32(rsp + pos + 4);
            const char *xml = (const char *)(rsp + pos + 8);
            CHECK(pos + 8 + dlen <= end);
            CHECK(memmem(xml, dlen, "<key>theme</key>", 16) != NULL);
            CHECK(memmem(xml, dlen, "dark&amp;&lt;1&gt;", 18) != NULL);
            saw_xml = 1;
        }
        CHECK(darwin_xpc_skip_value(rsp, end, &pos, 0));
    }
    CHECK(saw_xml);

    // Delete key and verify via batch op=5 (CFPreferencesMessages with NULL + domain read).
    rlen = build_cfprefsd_domain_req(req, sizeof(req), "com.example.test", "theme", NULL, 1);
    CHECK(darwin_cfprefsd_handle_xpc(cf, NULL, NULL, 0, req, rlen, rsp, sizeof(rsp)) > 16);

    w = (DarwinXpcWriter){.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 2u);
    darwin_xpc_write_kv_u64(&w, "CFPreferencesOperation", 5u);
    darwin_xpc_write_key(&w, "CFPreferencesMessages");
    arr = darwin_xpc_begin_container(&w, DARWIN_XPC_ARRAY, 2u);
    darwin_xpc_write_u32(&w, DARWIN_XPC_NULL);
    size_t sub = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 2u);
    darwin_xpc_write_kv_u64(&w, "CFPreferencesOperation", 1u);
    darwin_xpc_write_kv_str(&w, "CFPreferencesDomain", "com.example.test");
    darwin_xpc_end_container(&w, sub, 2u);
    darwin_xpc_end_container(&w, arr, 2u);
    darwin_xpc_end_container(&w, root, 2u);
    CHECK(!w.overflow);
    rn = darwin_cfprefsd_handle_xpc(cf, NULL, NULL, 0, req, w.pos, rsp, sizeof(rsp));
    CHECK(rn > 16 && darwin_xpc_begin_read_root(rsp, rn, &cnt, &pos, &end));
    CHECK_EQ(cnt, 1u);
    CHECK(!strcmp(darwin_xpc_read_key(rsp, end, &pos), "CFPreferencesMessages"));
    uint32_t acnt = 0;
    size_t aend = 0;
    CHECK(darwin_xpc_begin_read_container(rsp, end, &pos, DARWIN_XPC_ARRAY, &acnt, &aend));
    CHECK_EQ(acnt, 2u);
    CHECK_EQ(darwin_xpc_rd_u32(rsp + pos), DARWIN_XPC_NULL);

    // Built-in com.apple.dock default exposes persistent-apps array so NSUserDefaults is non-nil.
    rlen = build_cfprefsd_domain_req(req, sizeof(req), "com.apple.dock", NULL, NULL, 0);
    rn = darwin_cfprefsd_handle_xpc(cf, NULL, NULL, 0, req, rlen, rsp, sizeof(rsp));
    CHECK(rn > 16 && memmem(rsp, rn, "<key>persistent-apps</key>", 24) != NULL);

    darwin_cfprefsd_destroy(cf);
}

static int xpc_find_str(const unsigned char *xpc, size_t xpc_len, const char *key,
                        char *out, size_t cap) {
    uint32_t cnt = 0;
    size_t pos = 0, end = 0;
    if (!darwin_xpc_begin_read_root(xpc, xpc_len, &cnt, &pos, &end)) return 0;
    for (uint32_t i = 0; i < cnt && pos < end; ++i) {
        const char *k = darwin_xpc_read_key(xpc, end, &pos);
        if (!k) return 0;
        if (!strcmp(k, key)) return darwin_xpc_read_string(xpc, end, &pos, out, cap);
        if (!darwin_xpc_skip_value(xpc, end, &pos, 0)) return 0;
    }
    return 0;
}

static int xpc_find_u64(const unsigned char *xpc, size_t xpc_len, const char *key, uint64_t *val) {
    uint32_t cnt = 0;
    size_t pos = 0, end = 0;
    if (!darwin_xpc_begin_read_root(xpc, xpc_len, &cnt, &pos, &end)) return 0;
    for (uint32_t i = 0; i < cnt && pos < end; ++i) {
        const char *k = darwin_xpc_read_key(xpc, end, &pos);
        if (!k) return 0;
        if (!strcmp(k, key)) return darwin_xpc_read_u64(xpc, end, &pos, val);
        if (!darwin_xpc_skip_value(xpc, end, &pos, 0)) return 0;
    }
    return 0;
}

static void test_darwin_libinfo_and_lsd(void) {
    unsigned char req[1024], rsp[4096];
    char str[128];
    uint64_t uval = 0;

    // 1. libinfo: getpwuid(0) -> root, getpwuid(99999) -> error=2, getgrgid(20) -> staff, getgrouplist.
    DarwinXpcWriter w = {.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    size_t root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 3u);
    darwin_xpc_write_kv_i64(&w, "rpc_version", 2);
    darwin_xpc_write_kv_str(&w, "rpc_name", "getpwuid");
    darwin_xpc_write_kv_i64(&w, "uid", 0);
    darwin_xpc_end_container(&w, root, 3u);
    CHECK(!w.overflow);
    size_t rn = darwin_libinfo_handle_xpc(NULL, "/var/root", req, w.pos, rsp, sizeof(rsp));
    CHECK(rn > 16);
    CHECK(xpc_find_str(rsp, rn, "pw_name", str, sizeof(str)) && !strcmp(str, "root"));
    CHECK(xpc_find_str(rsp, rn, "pw_shell", str, sizeof(str)) && !strcmp(str, "/bin/sh"));

    w = (DarwinXpcWriter){.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 3u);
    darwin_xpc_write_kv_i64(&w, "rpc_version", 2);
    darwin_xpc_write_kv_str(&w, "rpc_name", "getpwuid");
    darwin_xpc_write_kv_i64(&w, "uid", 99999);
    darwin_xpc_end_container(&w, root, 3u);
    rn = darwin_libinfo_handle_xpc(NULL, NULL, req, w.pos, rsp, sizeof(rsp));
    CHECK(rn > 16 && xpc_find_u64(rsp, rn, "error", &uval) && uval == 2u);

    w = (DarwinXpcWriter){.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 3u);
    darwin_xpc_write_kv_i64(&w, "rpc_version", 2);
    darwin_xpc_write_kv_str(&w, "rpc_name", "getgrgid");
    darwin_xpc_write_kv_i64(&w, "gid", 20);
    darwin_xpc_end_container(&w, root, 3u);
    rn = darwin_libinfo_handle_xpc(NULL, NULL, req, w.pos, rsp, sizeof(rsp));
    CHECK(rn > 16 && xpc_find_str(rsp, rn, "gr_name", str, sizeof(str)) && !strcmp(str, "staff"));

    w = (DarwinXpcWriter){.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 4u);
    darwin_xpc_write_kv_i64(&w, "rpc_version", 2);
    darwin_xpc_write_kv_str(&w, "rpc_name", "getgrouplist");
    darwin_xpc_write_kv_str(&w, "name", "root");
    darwin_xpc_write_kv_i64(&w, "ngroups", 16);
    darwin_xpc_end_container(&w, root, 4u);
    rn = darwin_libinfo_handle_xpc(NULL, NULL, req, w.pos, rsp, sizeof(rsp));
    CHECK(rn > 16 && xpc_find_u64(rsp, rn, "count", &uval) && uval >= 1u);

    // 2. LaunchServices / quarantine-resolver: cmd=98 -> status=0; setHandler bplist17 -> YES/nil;
    // cmd=3 rejects unknown/malformed URL cleanly without crashing.
    w = (DarwinXpcWriter){.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 1u);
    darwin_xpc_write_kv_i64(&w, "cmd", 98);
    darwin_xpc_end_container(&w, root, 1u);
    rn = darwin_lsd_handle_xpc(NULL, DARWIN_LSD_QRES, req, w.pos, rsp, sizeof(rsp), NULL);
    CHECK(rn > 16 && xpc_find_u64(rsp, rn, "com.apple.coreservices.uiagent.status", &uval) && uval == 0);

    static const unsigned char set_handler_bp17[] = {
        0x62,0x70,0x6c,0x69,0x73,0x74,0x31,0x37,0xa0,0x64,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x7f,0x11,0x33,'s','e','t','H','a','n','d','l','e','r',':','v','e','r','s','i','o','n',':',
        'f','o','r','U','R','L','S','c','h','e','m','e',':','c','o','m','p','l','e','t','i','o','n',
        'H','a','n','d','l','e','r',':','\0',0x72,'v','\0',0xa0,0x64,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x79,'c','o','m','.','t','e','s','t','\0',0x76,'c','o','d','e','x','\0',0xe0,
    };
    w = (DarwinXpcWriter){.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 2u);
    darwin_xpc_write_kv_str(&w, "replysig", "v20@?0B8@\"NSError\"12");
    darwin_xpc_write_kv_data(&w, "root", set_handler_bp17, sizeof(set_handler_bp17));
    darwin_xpc_end_container(&w, root, 2u);
    rn = darwin_lsd_handle_xpc(NULL, DARWIN_LSD_MODIFYDB, req, w.pos, rsp, sizeof(rsp), NULL);
    CHECK(rn > 16);
    CHECK(memmem(rsp, rn, "bplist17", 8) != NULL);
    CHECK(memmem(rsp, rn, "v@?B@\"NSError\"", 14) != NULL);
    CHECK_EQ((unsigned char)rsp[rn - 3], 0xb0u);
    CHECK_EQ((unsigned char)rsp[rn - 2], 0xe0u);

    w = (DarwinXpcWriter){.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 2u);
    darwin_xpc_write_kv_i64(&w, "cmd", 3);
    darwin_xpc_write_kv_data(&w, "call", "invalid", 7);
    darwin_xpc_end_container(&w, root, 2u);
    rn = darwin_lsd_handle_xpc(NULL, DARWIN_LSD_QRES, req, w.pos, rsp, sizeof(rsp), NULL);
    CHECK(rn > 16 && memmem(rsp, rn, "NSOSStatusErrorDomain", 21) != NULL);
}

int main(void) {
    test_guarded_fd_and_replace();
    test_darwin_iflist();
    test_darwin_mdns_ipc();
    test_darwin_configd();
    test_darwin_necp();
    test_darwin_dnssd();
    test_darwin_xpc_and_cfprefsd();
    test_darwin_libinfo_and_lsd();
    return check_result();
}
