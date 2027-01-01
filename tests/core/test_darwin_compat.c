// Unit tests for portable Darwin compatibility semantics in runtime/core/:
//   - Guarded file descriptors (guest_fd_change_guard, guest_fd_replace)
//   - NET_RT_IFLIST / NET_RT_IFLIST2 routing table serialization (darwin_device_iflist)
//   - Built-in portable mini mDNSResponder IPC (darwin_mdns_connect)

#include "check.h"
#include "instance.h"
#include "core/fd/fd_table.h"
#include "core/fd/files.h"
#include "core/fd/sys_file.h"
#include "core/fs/tmpfs.h"
#include "core/linux_errno.h"
#include "abi/darwin/wire.h"
#include "personality/darwin/cfprefsd.h"
#include "personality/darwin/configd.h"
#include "personality/darwin/devices.h"
#include "personality/darwin/dnssd.h"
#include "personality/darwin/libinfo.h"
#include "personality/darwin/lsd.h"
#include "personality/darwin/mdns.h"
#include "personality/darwin/necp.h"
#include "personality/darwin/pasteboard.h"
#include "personality/darwin/trustd.h"
#include "personality/darwin/xpc.h"
#include "personality/darwin/xpc_launch.h"
#include "personality/darwin/internal.h"
#include "personality/darwin/shared.h"

#include <stdint.h>
#include <string.h>

// An instance that runs Darwin programs: the same memory for each, one after the other.
static void darwin_instance_start(TestInstance *test, int32_t pid) {
    static KernelDarwinInstanceShared shared;
    test_instance_start_in(test, &shared.instance, pid);
    kernel_darwin_instance_add(&test->local);
}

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
    darwin_instance_start(&inst, 100);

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
    if (!res || !res->ops || !res->ops->write || !res->ops->read) return;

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
    write_be32(req + 12, 15); // MDNS_OP_ADDRINFO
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
    kernel_current = NULL;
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
    kernel_current = NULL;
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

    // mbr_identifier_translate: uid(0) -> uuid -> uid(0), and gid(20) -> uuid -> gid(20).
    uint8_t le_zero[4] = {0, 0, 0, 0};
    w = (DarwinXpcWriter){.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 5u);
    darwin_xpc_write_kv_i64(&w, "rpc_version", 2);
    darwin_xpc_write_kv_str(&w, "rpc_name", "mbr_identifier_translate");
    darwin_xpc_write_kv_i64(&w, "type", 0);
    darwin_xpc_write_kv_i64(&w, "requesting", 6);
    darwin_xpc_write_kv_data(&w, "identifier", le_zero, sizeof(le_zero));
    darwin_xpc_end_container(&w, root, 5u);
    rn = darwin_libinfo_handle_xpc(NULL, "/var/root", req, w.pos, rsp, sizeof(rsp));
    CHECK(rn > 16 && xpc_find_u64(rsp, rn, "rectype", &uval) && uval == 1u);
    const unsigned char expected_uid0_uuid[16] = {
        0xff, 0xff, 0xee, 0xee, 0xdd, 0xdd, 0xcc, 0xcc, 0xbb, 0xbb, 0xaa, 0xaa, 0, 0, 0, 0,
    };
    CHECK(memmem(rsp, rn, expected_uid0_uuid, 16) != NULL);

    w = (DarwinXpcWriter){.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 5u);
    darwin_xpc_write_kv_i64(&w, "rpc_version", 2);
    darwin_xpc_write_kv_str(&w, "rpc_name", "mbr_identifier_translate");
    darwin_xpc_write_kv_i64(&w, "type", 6);
    darwin_xpc_write_kv_i64(&w, "requesting", 30);
    darwin_xpc_write_kv_data(&w, "identifier", expected_uid0_uuid, sizeof(expected_uid0_uuid));
    darwin_xpc_end_container(&w, root, 5u);
    rn = darwin_libinfo_handle_xpc(NULL, "/var/root", req, w.pos, rsp, sizeof(rsp));
    CHECK(rn > 16 && xpc_find_u64(rsp, rn, "rectype", &uval) && uval == 1u);
    CHECK(memmem(rsp, rn, le_zero, sizeof(le_zero)) != NULL);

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

    static const unsigned char get_store_bp17[] = {
        0x62,0x70,0x6c,0x69,0x73,0x74,0x31,0x37,0xa0,0x49,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x7f,0x11,0x31,'g','e','t','S','e','r','v','e','r','S','t','o','r','e','N','o','n',
        'B','l','o','c','k','i','n','g','W','i','t','h','C','o','m','p','l','e','t','i','o',
        'n','H','a','n','d','l','e','r',':','\0',0x7c,'v','2','4','@','0',':','8','@','?',
        '1','6','\0',
    };
    static unsigned char store_rsp[16384];
    w = (DarwinXpcWriter){.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 2u);
    darwin_xpc_write_kv_str(&w, "replysig", "v44@?0@\"_CSStore\"8@\"FSNode\"16@\"NSXPCListenerEndpoint\"24B32@\"NSError\"36");
    darwin_xpc_write_kv_data(&w, "root", get_store_bp17, sizeof(get_store_bp17));
    darwin_xpc_end_container(&w, root, 2u);
    rn = darwin_lsd_handle_xpc(NULL, DARWIN_LSD_MAPDB, req, w.pos, store_rsp, sizeof(store_rsp), NULL);
    CHECK(rn > 4096);
    CHECK(memmem(store_rsp, rn, "_CSStore", 8) != NULL);
    CHECK(memmem(store_rsp, rn, "FSNode", 6) != NULL);
    CHECK(memmem(store_rsp, rn, "bdsl", 4) != NULL);

    static const unsigned char get_prefs_bp17[] = {
        0x62,0x70,0x6c,0x69,0x73,0x74,0x31,0x37,0xa0,0x3d,0x00,0x00,0x00,0x00,0x00,0x00,0x00,
        0x7f,0x11,0x25,'g','e','t','P','r','e','f','e','r','e','n','c','e','s','W','i','t','h',
        'C','o','m','p','l','e','t','i','o','n','H','a','n','d','l','e','r',':','\0',
        0x7c,'v','2','4','@','0',':','8','@','?','1','6','\0',
    };
    w = (DarwinXpcWriter){.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 2u);
    darwin_xpc_write_kv_str(&w, "replysig", "v24@?0@\"NSDictionary\"8@\"NSError\"16");
    darwin_xpc_write_kv_data(&w, "root", get_prefs_bp17, sizeof(get_prefs_bp17));
    darwin_xpc_end_container(&w, root, 2u);
    rn = darwin_lsd_handle_xpc(NULL, DARWIN_LSD_MAPDB, req, w.pos, rsp, sizeof(rsp), NULL);
    CHECK(rn > 16);
    CHECK(memmem(rsp, rn, "NSDictionary", 12) != NULL);
    CHECK_EQ((unsigned char)rsp[rn - 2], 0xe0u);
}

static void read_vfs_file_exact(KernelFiles *files, const char *path, char *out, size_t cap, size_t *len_out) {
    KernelPath kp;
    CHECK_EQ(kernel_path_resolve(files, KERNEL_AT_FDCWD, path, KERNEL_PATH_FOLLOW, &kp), 0);
    KernelOpened opened = {0};
    CHECK(kp.mount && kp.mount->ops && kp.mount->ops->open);
    CHECK_EQ(kp.mount->ops->open(kp.mount->fs, kp.node, kp.rest, KOPEN_RDONLY, 0, NULL, &opened), 0);
    int64_t n = opened.resource.ops->pread(opened.resource.metadata, out, cap, 0);
    CHECK(n > 0);
    *len_out = (size_t)n;
    kernel_opened_release(&opened);
    kernel_path_release(&kp);
}

static void test_darwin_home_wallpaper_seed(void) {
    static KernelTmpFs root_fs, ro_fs;
    CHECK_EQ(kernel_tmpfs_attach(&root_fs, NULL, "/"), 0);
    CHECK_EQ(kernel_tmpfs_attach(&ro_fs, NULL, "/ro_home"), 0);

    GuestFdTable table;
    guest_fd_table_init(&table);
    KernelFiles files;
    CHECK_EQ(kernel_files_init(&files, &table, GUEST_AARCH64, NULL), 0);
    CHECK(kernel_files_mount(&files, "/ro_home", &kernel_tmpfs_ops, &ro_fs,
                             (KernelFsNode){0}, KERNEL_MOUNT_READ_ONLY) != NULL);
    CHECK(kernel_files_mount(&files, "/", &kernel_tmpfs_ops, &root_fs, (KernelFsNode){0}, 0) != NULL);

    // Create /home, /home/user, and /home/custom in writable root_fs.
    const char *mk[] = {
        "/home", "/home/user", "/home/custom",
        "/home/custom/Library",
        "/home/custom/Library/Application Support",
        "/home/custom/Library/Application Support/com.apple.wallpaper",
        "/home/custom/Library/Application Support/com.apple.wallpaper/Store",
    };
    KernelNewOwner owner = {.uid = 501, .gid = 20};
    for (size_t i = 0; i < sizeof(mk) / sizeof(mk[0]); ++i) {
        KernelPath kp;
        CHECK_EQ(kernel_path_resolve(&files, KERNEL_AT_FDCWD, mk[i], KERNEL_PATH_ENTRY, &kp), 0);
        CHECK_EQ(kp.mount->ops->mkdir(kp.mount->fs, kp.node, kp.rest, 0755u, &owner), 0);
        kernel_path_release(&kp);
    }
    // Pre-populate /home/custom/.../Index.plist so we can verify it is never overwritten.
    {
        KernelPath kp;
        CHECK_EQ(kernel_path_resolve(&files, KERNEL_AT_FDCWD,
                                     "/home/custom/Library/Application Support/com.apple.wallpaper/Store/Index.plist",
                                     KERNEL_PATH_ENTRY, &kp),
                 0);
        KernelOpened opened = {0};
        CHECK_EQ(kp.mount->ops->open(kp.mount->fs, kp.node, kp.rest,
                                     KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL, 0644u, &owner, &opened),
                 0);
        CHECK_EQ(opened.resource.ops->pwrite(opened.resource.metadata, "CUSTOM_KEEP", 11, 0), 11);
        kernel_opened_release(&opened);
        kernel_path_release(&kp);
    }

    char home_buf[256] = {0};
    KernelStat st = {0};
    char probe[KERNEL_PATH_MAX];

    // 1. Missing HOME -> does not create anything.
    char *env_missing[] = {"HOME=/missing"};
    darwin_cfprefsd_prepare_home(&files, 501, 20, 1, env_missing, 1, home_buf, sizeof(home_buf));
    CHECK(!strcmp(home_buf, "/missing"));
    strcpy(probe, "/missing");
    CHECK(kernel_files_stat_named(&files, KERNEL_AT_FDCWD, probe, 0, &st, NULL, NULL, 0) != 0);

    // 2. Non-Mach-O (Linux ELF) -> populates home_out, does not seed Apple wallpaper Store.
    char *env_user[] = {"PATH=/bin", "HOME=/home/user"};
    darwin_cfprefsd_prepare_home(&files, 501, 20, 0, env_user, 2, home_buf, sizeof(home_buf));
    CHECK(!strcmp(home_buf, "/home/user"));
    strcpy(probe, "/home/user/Library");
    CHECK(kernel_files_stat_named(&files, KERNEL_AT_FDCWD, probe, 0, &st, NULL, NULL, 0) != 0);

    // 3. Read-only mount -> silently skipped without creating Store.
    char *env_ro[] = {"HOME=/ro_home"};
    darwin_cfprefsd_prepare_home(&files, 501, 20, 1, env_ro, 1, home_buf, sizeof(home_buf));
    CHECK(!strcmp(home_buf, "/ro_home"));
    strcpy(probe, "/ro_home/Library");
    CHECK(kernel_files_stat_named(&files, KERNEL_AT_FDCWD, probe, 0, &st, NULL, NULL, 0) != 0);

    // 4. Mach-O with writable existing HOME -> creates Store dir + valid 296-byte bplist00 Index.plist.
    darwin_cfprefsd_prepare_home(&files, 501, 20, 1, env_user, 2, home_buf, sizeof(home_buf));
    CHECK(!strcmp(home_buf, "/home/user"));
    strcpy(probe, "/home/user/Library/Application Support/com.apple.wallpaper/Store");
    CHECK_EQ(kernel_files_stat_named(&files, KERNEL_AT_FDCWD, probe, 0, &st, NULL, NULL, 0), 0);
    CHECK_EQ(st.mode & KERNEL_S_IFMT, KERNEL_S_IFDIR);
    strcpy(probe, "/home/user/Library/Application Support/com.apple.wallpaper/Store/Index.plist");
    CHECK_EQ(kernel_files_stat_named(&files, KERNEL_AT_FDCWD, probe, 0, &st, NULL, NULL, 0), 0);
    CHECK_EQ(st.mode & KERNEL_S_IFMT, KERNEL_S_IFREG);

    char plist[512] = {0};
    size_t plist_len = 0;
    read_vfs_file_exact(&files, "/home/user/Library/Application Support/com.apple.wallpaper/Store/Index.plist",
                        plist, sizeof(plist), &plist_len);
    CHECK_EQ(plist_len, 296u);
    CHECK(!memcmp(plist, "bplist00", 8));
    CHECK(memmem(plist, plist_len, "AllSpacesAndDisplays", 20) != NULL);
    CHECK(memmem(plist, plist_len, "SystemDefault", 13) != NULL);
    CHECK(memmem(plist, plist_len, "default", 7) != NULL);

    // 5. Existing custom Index.plist is never overwritten.
    char *env_custom[] = {"HOME=/home/custom"};
    darwin_cfprefsd_prepare_home(&files, 501, 20, 1, env_custom, 1, home_buf, sizeof(home_buf));
    plist_len = 0;
    read_vfs_file_exact(&files, "/home/custom/Library/Application Support/com.apple.wallpaper/Store/Index.plist",
                        plist, sizeof(plist), &plist_len);
    CHECK_EQ(plist_len, 11u);
    CHECK(!memcmp(plist, "CUSTOM_KEEP", 11));

    kernel_files_release(&files);
    guest_fd_table_close_all(&table);
    kernel_current = NULL;
}

static void test_darwin_pasteboard(void) {
    TestInstance inst;
    darwin_instance_start(&inst, 200);
    DarwinPasteboardState *pb1 = darwin_pasteboard_create();
    DarwinPasteboardState *pb2 = darwin_pasteboard_create();
    CHECK(pb1 != NULL && pb2 != NULL);

    unsigned char req[1024], rsp[2048];
    uint64_t gen = 0;

    // 1. Create general pasteboard.
    DarwinXpcWriter w = {.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    size_t root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 2u);
    darwin_xpc_write_kv_str(&w, "com.apple.pboard.message", "com.apple.pboard.create");
    darwin_xpc_write_kv_str(&w, "com.apple.pboard.pboardName", "Apple CFPasteboard general");
    darwin_xpc_end_container(&w, root, 2u);
    CHECK(!w.overflow);
    size_t rn = darwin_pasteboard_handle_xpc(pb1, &inst.task, req, w.pos, rsp, sizeof(rsp));
    CHECK(rn > 16 && xpc_find_u64(rsp, rn, "com.apple.pboard.generation", &gen) && gen >= 1u);

    // 2. begin-generation + register-entries on pb1 publishes into KernelDarwinShared.clipboard.
    w = (DarwinXpcWriter){.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 2u);
    darwin_xpc_write_kv_str(&w, "com.apple.pboard.message", "com.apple.pboard.begin-generation");
    darwin_xpc_write_kv_str(&w, "com.apple.pboard.pboardName", "Apple CFPasteboard general");
    darwin_xpc_end_container(&w, root, 2u);
    rn = darwin_pasteboard_handle_xpc(pb1, &inst.task, req, w.pos, rsp, sizeof(rsp));
    CHECK(rn > 16 && xpc_find_u64(rsp, rn, "com.apple.pboard.generation", &gen) && gen >= 2u);

    w = (DarwinXpcWriter){.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 3u);
    darwin_xpc_write_kv_str(&w, "com.apple.pboard.message", "com.apple.pboard.register-entries");
    darwin_xpc_write_kv_str(&w, "com.apple.pboard.pboardName", "Apple CFPasteboard general");
    darwin_xpc_write_key(&w, "com.apple.pboard.entry-array");
    size_t arr = darwin_xpc_begin_container(&w, DARWIN_XPC_ARRAY, 1u);
    size_t ent = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 5u);
    darwin_xpc_write_kv_i64(&w, "identifier", 7);
    darwin_xpc_write_kv_u64(&w, "dataflags", 0x20000000u);
    darwin_xpc_write_kv_bool(&w, "hidden", 0);
    darwin_xpc_write_kv_str(&w, "flavorName", "public.utf8-plain-text");
    darwin_xpc_write_kv_data(&w, "data", "HELLO_CORE_PB", 13);
    darwin_xpc_end_container(&w, ent, 5u);
    darwin_xpc_end_container(&w, arr, 1u);
    darwin_xpc_end_container(&w, root, 3u);
    CHECK(!w.overflow);
    rn = darwin_pasteboard_handle_xpc(pb1, &inst.task, req, w.pos, rsp, sizeof(rsp));
    CHECK(rn > 16);
    CHECK_EQ(kernel_darwin_shared(&inst.local.instance)->clipboard.origin, 2u);
    CHECK_EQ(kernel_darwin_shared(&inst.local.instance)->clipboard.length, 13u);
    CHECK(!memcmp(kernel_darwin_shared(&inst.local.instance)->clipboard.text, "HELLO_CORE_PB", 13));

    // 3. A second process state (pb2) sees the shared clipboard via refresh-cache + request-data.
    w = (DarwinXpcWriter){.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 3u);
    darwin_xpc_write_kv_str(&w, "com.apple.pboard.message", "com.apple.pboard.refresh-cache");
    darwin_xpc_write_kv_str(&w, "com.apple.pboard.pboardName", "Apple CFPasteboard general");
    darwin_xpc_write_kv_bool(&w, "com.apple.pboard.includeAvailableData", 0);
    darwin_xpc_end_container(&w, root, 3u);
    rn = darwin_pasteboard_handle_xpc(pb2, &inst.task, req, w.pos, rsp, sizeof(rsp));
    CHECK(rn > 16 && memmem(rsp, rn, "public.utf8-plain-text", 22) != NULL);

    w = (DarwinXpcWriter){.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&w);
    root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 3u);
    darwin_xpc_write_kv_str(&w, "com.apple.pboard.message", "com.apple.pboard.request-data");
    darwin_xpc_write_kv_str(&w, "com.apple.pboard.pboardName", "Apple CFPasteboard general");
    darwin_xpc_write_key(&w, "com.apple.pboard.entry");
    ent = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 2u);
    darwin_xpc_write_kv_i64(&w, "identifier", 1);
    darwin_xpc_write_kv_str(&w, "flavorName", "public.utf8-plain-text");
    darwin_xpc_end_container(&w, ent, 2u);
    darwin_xpc_end_container(&w, root, 3u);
    rn = darwin_pasteboard_handle_xpc(pb2, &inst.task, req, w.pos, rsp, sizeof(rsp));
    CHECK(rn > 16 && memmem(rsp, rn, "HELLO_CORE_PB", 13) != NULL);

    // 4. Host-origin update in KernelDarwinClipboard propagates to pb1 on next request-data.
    memcpy(kernel_darwin_shared(&inst.local.instance)->clipboard.text, "FROM_HOST_CLIP", 14);
    kernel_darwin_shared(&inst.local.instance)->clipboard.length = 14;
    kernel_darwin_shared(&inst.local.instance)->clipboard.origin = 1;
    kernel_darwin_shared(&inst.local.instance)->clipboard.serial += 1;
    rn = darwin_pasteboard_handle_xpc(pb1, &inst.task, req, w.pos, rsp, sizeof(rsp));
    CHECK(rn > 16 && memmem(rsp, rn, "FROM_HOST_CLIP", 14) != NULL);

    darwin_pasteboard_destroy(pb1);
    darwin_pasteboard_destroy(pb2);
    kernel_local_instance_destroy(&inst.local);
    kernel_current = NULL;
}

static void test_darwin_xpc_bundle_discovery(void) {
    // 1. XML plist extraction
    const char *xml =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\"><dict>\n"
        "  <key>CFBundleExecutable</key>\n"
        "  <string>Installer</string>\n"
        "  <key>CFBundleIdentifier</key>\n"
        "  <string>org.sparkle-project.InstallerLauncher</string>\n"
        "</dict></plist>\n";
    char bid[128], exe[128];
    CHECK(darwin_xpc_plist_extract((const unsigned char *)xml, strlen(xml), bid, sizeof(bid), exe, sizeof(exe)));
    CHECK(!strcmp(bid, "org.sparkle-project.InstallerLauncher"));
    CHECK(!strcmp(exe, "Installer"));

    // 2. VFS discovery under .app/Contents/XPCServices and .app/Contents/Frameworks/*.framework/XPCServices
    static KernelTmpFs xpc_fs;
    CHECK_EQ(kernel_tmpfs_attach(&xpc_fs, NULL, "/"), 0);
    GuestFdTable table;
    guest_fd_table_init(&table);
    KernelFiles files;
    CHECK_EQ(kernel_files_init(&files, &table, GUEST_AARCH64, NULL), 0);
    CHECK(kernel_files_mount(&files, "/", &kernel_tmpfs_ops, &xpc_fs, (KernelFsNode){0}, 0) != NULL);
    KernelNewOwner owner = {.uid = 0, .gid = 0};
    const char *dirs[] = {
        "/Apps", "/Apps/Demo.app", "/Apps/Demo.app/Contents", "/Apps/Demo.app/Contents/MacOS",
        "/Apps/Demo.app/Contents/XPCServices", "/Apps/Demo.app/Contents/XPCServices/Echo.xpc",
        "/Apps/Demo.app/Contents/XPCServices/Echo.xpc/Contents",
        "/Apps/Demo.app/Contents/XPCServices/Echo.xpc/Contents/MacOS",
        "/Apps/Demo.app/Contents/Frameworks",
        "/Apps/Demo.app/Contents/Frameworks/Sparkle.framework",
        "/Apps/Demo.app/Contents/Frameworks/Sparkle.framework/XPCServices",
        "/Apps/Demo.app/Contents/Frameworks/Sparkle.framework/XPCServices/Installer.xpc",
        "/Apps/Demo.app/Contents/Frameworks/Sparkle.framework/XPCServices/Installer.xpc/Contents",
        "/Apps/Demo.app/Contents/Frameworks/Sparkle.framework/XPCServices/Installer.xpc/Contents/MacOS",
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
        KernelPath kp;
        CHECK_EQ(kernel_path_resolve(&files, KERNEL_AT_FDCWD, dirs[i], KERNEL_PATH_ENTRY, &kp), 0);
        CHECK_EQ(kp.mount->ops->mkdir(kp.mount->fs, kp.node, kp.rest, 0755u, &owner), 0);
        kernel_path_release(&kp);
    }
    const char *echo_xml =
        "<plist><dict><key>CFBundleIdentifier</key><string>org.vmia.echo</string>"
        "<key>CFBundleExecutable</key><string>EchoSvc</string></dict></plist>";
    const struct { const char *path; const char *data; } seed_files[] = {
        {"/Apps/Demo.app/Contents/XPCServices/Echo.xpc/Contents/Info.plist", echo_xml},
        {"/Apps/Demo.app/Contents/XPCServices/Echo.xpc/Contents/MacOS/EchoSvc", "#!/bin/sh\n"},
        {"/Apps/Demo.app/Contents/Frameworks/Sparkle.framework/XPCServices/Installer.xpc/Contents/Info.plist", xml},
        {"/Apps/Demo.app/Contents/Frameworks/Sparkle.framework/XPCServices/Installer.xpc/Contents/MacOS/Installer", "#!/bin/sh\n"},
    };
    for (size_t i = 0; i < sizeof(seed_files) / sizeof(seed_files[0]); ++i) {
        KernelPath kp;
        CHECK_EQ(kernel_path_resolve(&files, KERNEL_AT_FDCWD, seed_files[i].path, KERNEL_PATH_ENTRY, &kp), 0);
        KernelOpened opened = {0};
        CHECK_EQ(kp.mount->ops->open(kp.mount->fs, kp.node, kp.rest,
                                     KOPEN_WRONLY | KOPEN_CREAT | KOPEN_TRUNC, 0755u, &owner, &opened), 0);
        size_t slen = strlen(seed_files[i].data);
        CHECK_EQ(opened.resource.ops->pwrite(opened.resource.metadata, seed_files[i].data, slen, 0), (int64_t)slen);
        kernel_opened_release(&opened);
        kernel_path_release(&kp);
    }

    char found[512];
    CHECK(darwin_xpc_find_service_exec(&files, "/Apps/Demo.app/Contents/MacOS/Demo",
                                       "org.vmia.echo", found, sizeof(found)));
    CHECK(!strcmp(found, "/Apps/Demo.app/Contents/XPCServices/Echo.xpc/Contents/MacOS/EchoSvc"));

    CHECK(darwin_xpc_find_service_exec(&files, "/Apps/Demo.app/Contents/MacOS/Demo",
                                       "org.sparkle-project.InstallerLauncher", found, sizeof(found)));
    CHECK(!strcmp(found, "/Apps/Demo.app/Contents/Frameworks/Sparkle.framework/XPCServices/Installer.xpc/Contents/MacOS/Installer"));

    CHECK(!darwin_xpc_find_service_exec(&files, "/Apps/Demo.app/Contents/MacOS/Demo",
                                        "org.vmia.nonexistent", found, sizeof(found)));
    CHECK(!darwin_xpc_find_service_exec(&files, "/usr/bin/tool",
                                        "org.vmia.echo", found, sizeof(found)));

    kernel_files_release(&files);
    guest_fd_table_close_all(&table);
    kernel_current = NULL;
}

static void write_xpc_data_elem(DarwinXpcWriter *w, const void *data, size_t len) {
    darwin_xpc_write_u32(w, DARWIN_XPC_DATA);
    darwin_xpc_write_u32(w, (uint32_t)len);
    darwin_xpc_write_bytes(w, data, len);
    size_t rem = len & 3u;
    if (rem) darwin_xpc_write_zero(w, 4u - rem);
}

static void write_xpc_kv_double(DarwinXpcWriter *w, const char *key, double val) {
    uint64_t bits = 0;
    memcpy(&bits, &val, sizeof(bits));
    darwin_xpc_write_key(w, key);
    darwin_xpc_write_u32(w, DARWIN_XPC_DOUBLE);
    darwin_xpc_write_u64(w, bits);
}

static size_t build_trustd_eval_req(unsigned char *buf, size_t cap,
                                    const unsigned char *leaf, size_t leaf_len,
                                    const unsigned char *ca, size_t ca_len,
                                    int include_anchor, int keychains_allowed,
                                    const char *hostname, double verify_date) {
    DarwinXpcWriter w = {.buf = buf, .cap = cap};
    darwin_xpc_write_header(&w);
    uint32_t root_count = include_anchor ? 6u : 5u;
    size_t root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, root_count);
    darwin_xpc_write_kv_u64(&w, "operation", 8u);
    write_xpc_kv_double(&w, "verifyDate", verify_date);
    darwin_xpc_write_kv_bool(&w, "keychainsAllowed", keychains_allowed);
    darwin_xpc_write_key(&w, "certificates");
    size_t certs = darwin_xpc_begin_container(&w, DARWIN_XPC_ARRAY, 2u);
    write_xpc_data_elem(&w, leaf, leaf_len);
    write_xpc_data_elem(&w, ca, ca_len);
    darwin_xpc_end_container(&w, certs, 2u);
    if (include_anchor) {
        darwin_xpc_write_key(&w, "anchors");
        size_t anc = darwin_xpc_begin_container(&w, DARWIN_XPC_ARRAY, 1u);
        write_xpc_data_elem(&w, ca, ca_len);
        darwin_xpc_end_container(&w, anc, 1u);
    }
    darwin_xpc_write_key(&w, "policies");
    size_t pols = darwin_xpc_begin_container(&w, DARWIN_XPC_ARRAY, 1u);
    size_t pair = darwin_xpc_begin_container(&w, DARWIN_XPC_ARRAY, 2u);
    darwin_xpc_write_str(&w, "1.2.840.113635.100.1.3.1++sslServer");
    size_t opts = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, hostname ? 1u : 0u);
    if (hostname) darwin_xpc_write_kv_str(&w, "SSLHostname", hostname);
    darwin_xpc_end_container(&w, opts, hostname ? 1u : 0u);
    darwin_xpc_end_container(&w, pair, 2u);
    darwin_xpc_end_container(&w, pols, 1u);
    darwin_xpc_end_container(&w, root, root_count);
    return w.overflow ? 0 : w.pos;
}

static int parse_trustd_reply(const unsigned char *rsp, size_t rsp_len,
                              int64_t *result_out, uint32_t *chain_count_out,
                              const unsigned char **details_out, size_t *details_len_out) {
    uint32_t count = 0;
    size_t pos = 0, end = 0;
    if (!darwin_xpc_begin_read_root(rsp, rsp_len, &count, &pos, &end)) return 0;
    int got_result = 0;
    *chain_count_out = 0;
    *details_out = NULL;
    *details_len_out = 0;
    for (uint32_t i = 0; i < count && pos < end; ++i) {
        const char *k = darwin_xpc_read_key(rsp, end, &pos);
        if (!k) return 0;
        if (!strcmp(k, "result")) {
            uint64_t v = 0;
            if (!darwin_xpc_read_u64(rsp, end, &pos, &v)) return 0;
            *result_out = (int64_t)v;
            got_result = 1;
        } else if (!strcmp(k, "chain")) {
            uint32_t c = 0;
            size_t cend = 0;
            if (!darwin_xpc_begin_read_container(rsp, end, &pos, DARWIN_XPC_ARRAY, &c, &cend)) return 0;
            *chain_count_out = c;
            pos = cend;
        } else if (!strcmp(k, "details")) {
            if (!darwin_xpc_read_data(rsp, end, &pos, details_out, details_len_out)) return 0;
        } else {
            if (!darwin_xpc_skip_value(rsp, end, &pos, 0)) return 0;
        }
    }
    return got_result;
}

static int mem_contains(const unsigned char *hay, size_t hay_len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || nlen > hay_len) return 0;
    for (size_t i = 0; i + nlen <= hay_len; ++i) {
        if (memcmp(hay + i, needle, nlen) == 0) return 1;
    }
    return 0;
}

static void test_darwin_trustd(void) {
    static const unsigned char kCaDer[360] = {
        0x30, 0x82, 0x01, 0x64, 0x30, 0x82, 0x01, 0x0a, 0xa0, 0x03, 0x02, 0x01, 0x02, 0x02, 0x14, 0x46,
        0x06, 0xcb, 0xa8, 0x82, 0x49, 0x39, 0x6c, 0x21, 0x8a, 0x12, 0x4c, 0x45, 0x54, 0x65, 0x87, 0xa7,
        0xcb, 0x59, 0x9d, 0x30, 0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02, 0x30,
        0x17, 0x31, 0x15, 0x30, 0x13, 0x06, 0x03, 0x55, 0x04, 0x03, 0x0c, 0x0c, 0x56, 0x4d, 0x49, 0x41,
        0x20, 0x55, 0x6e, 0x69, 0x74, 0x20, 0x43, 0x41, 0x30, 0x20, 0x17, 0x0d, 0x32, 0x36, 0x31, 0x32,
        0x31, 0x35, 0x30, 0x39, 0x34, 0x36, 0x30, 0x38, 0x5a, 0x18, 0x0f, 0x32, 0x31, 0x32, 0x36, 0x31,
        0x31, 0x32, 0x31, 0x30, 0x39, 0x34, 0x36, 0x30, 0x38, 0x5a, 0x30, 0x17, 0x31, 0x15, 0x30, 0x13,
        0x06, 0x03, 0x55, 0x04, 0x03, 0x0c, 0x0c, 0x56, 0x4d, 0x49, 0x41, 0x20, 0x55, 0x6e, 0x69, 0x74,
        0x20, 0x43, 0x41, 0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,
        0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00, 0x04, 0xea, 0x25,
        0x05, 0xd4, 0x48, 0x98, 0xc4, 0x97, 0x00, 0x4d, 0x2e, 0xa8, 0x39, 0x42, 0xb8, 0x4e, 0x6a, 0x66,
        0xdc, 0x34, 0xbe, 0x71, 0x55, 0xca, 0xd9, 0x59, 0x0e, 0x17, 0xc2, 0xef, 0xff, 0x28, 0x69, 0x69,
        0x59, 0x05, 0xbd, 0x51, 0x47, 0xf4, 0x5e, 0x4f, 0x7d, 0x26, 0x6a, 0xd1, 0x78, 0x39, 0xb7, 0x17,
        0xa3, 0x8f, 0xea, 0x6e, 0x17, 0x4b, 0x1a, 0xeb, 0xd2, 0xe5, 0xa4, 0xf1, 0xb2, 0x48, 0xa3, 0x32,
        0x30, 0x30, 0x30, 0x1d, 0x06, 0x03, 0x55, 0x1d, 0x0e, 0x04, 0x16, 0x04, 0x14, 0x78, 0xcf, 0x1b,
        0x41, 0xb1, 0x16, 0x3b, 0x18, 0x78, 0x80, 0xdc, 0xa0, 0x0c, 0xd4, 0xd5, 0x31, 0x03, 0xca, 0x9f,
        0x14, 0x30, 0x0f, 0x06, 0x03, 0x55, 0x1d, 0x13, 0x01, 0x01, 0xff, 0x04, 0x05, 0x30, 0x03, 0x01,
        0x01, 0xff, 0x30, 0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02, 0x03, 0x48,
        0x00, 0x30, 0x45, 0x02, 0x20, 0x02, 0x1b, 0x78, 0xe9, 0x8a, 0xc9, 0x8c, 0x70, 0xf3, 0x3a, 0x01,
        0xa8, 0x8a, 0x8e, 0x70, 0xe7, 0x6b, 0xe1, 0xc7, 0xb2, 0x7a, 0x59, 0x29, 0xa3, 0x06, 0x39, 0xfe,
        0x12, 0x32, 0x1f, 0x8b, 0xa6, 0x02, 0x21, 0x00, 0xf8, 0xda, 0xe7, 0x6c, 0xbb, 0xd2, 0x36, 0xa4,
        0xba, 0x0c, 0xa0, 0x0d, 0xb1, 0x62, 0xc1, 0xa9, 0x58, 0x03, 0xcb, 0x2d, 0xf9, 0x24, 0xa6, 0x96,
        0x38, 0x03, 0xd8, 0xfb, 0x57, 0x42, 0x68, 0x55,
    };
    static const unsigned char kLeafDer[389] = {
        0x30, 0x82, 0x01, 0x81, 0x30, 0x82, 0x01, 0x28, 0xa0, 0x03, 0x02, 0x01, 0x02, 0x02, 0x14, 0x12,
        0xb6, 0xd5, 0x05, 0x96, 0xee, 0xc9, 0xb2, 0x70, 0xdb, 0x5a, 0x1d, 0x9e, 0x9c, 0xe2, 0xd9, 0xff,
        0xec, 0xed, 0x33, 0x30, 0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02, 0x30,
        0x17, 0x31, 0x15, 0x30, 0x13, 0x06, 0x03, 0x55, 0x04, 0x03, 0x0c, 0x0c, 0x56, 0x4d, 0x49, 0x41,
        0x20, 0x55, 0x6e, 0x69, 0x74, 0x20, 0x43, 0x41, 0x30, 0x20, 0x17, 0x0d, 0x32, 0x36, 0x31, 0x32,
        0x31, 0x35, 0x30, 0x39, 0x34, 0x36, 0x30, 0x38, 0x5a, 0x18, 0x0f, 0x32, 0x31, 0x32, 0x36, 0x31,
        0x31, 0x32, 0x31, 0x30, 0x39, 0x34, 0x36, 0x30, 0x38, 0x5a, 0x30, 0x1b, 0x31, 0x19, 0x30, 0x17,
        0x06, 0x03, 0x55, 0x04, 0x03, 0x0c, 0x10, 0x74, 0x72, 0x75, 0x73, 0x74, 0x64, 0x2e, 0x76, 0x6d,
        0x69, 0x61, 0x2e, 0x74, 0x65, 0x73, 0x74, 0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48,
        0xce, 0x3d, 0x02, 0x01, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0x03, 0x42,
        0x00, 0x04, 0x93, 0xc3, 0x01, 0xd3, 0x8d, 0xc8, 0xc6, 0x7f, 0x24, 0xa1, 0x15, 0x29, 0x84, 0xf6,
        0xd1, 0xac, 0x61, 0x38, 0x8c, 0x74, 0x50, 0x50, 0x21, 0x18, 0xe0, 0xcf, 0x0b, 0x68, 0x3c, 0x46,
        0x71, 0xf9, 0x37, 0x51, 0xd8, 0xee, 0x5a, 0x40, 0x64, 0x33, 0x86, 0xe6, 0x7f, 0x03, 0xa1, 0xb7,
        0x37, 0x78, 0xe6, 0x8b, 0x73, 0x45, 0xd4, 0x19, 0x87, 0x50, 0x40, 0xf1, 0x82, 0x25, 0x79, 0xed,
        0x46, 0x5e, 0xa3, 0x4c, 0x30, 0x4a, 0x30, 0x1b, 0x06, 0x03, 0x55, 0x1d, 0x11, 0x04, 0x14, 0x30,
        0x12, 0x82, 0x10, 0x74, 0x72, 0x75, 0x73, 0x74, 0x64, 0x2e, 0x76, 0x6d, 0x69, 0x61, 0x2e, 0x74,
        0x65, 0x73, 0x74, 0x30, 0x09, 0x06, 0x03, 0x55, 0x1d, 0x13, 0x04, 0x02, 0x30, 0x00, 0x30, 0x0b,
        0x06, 0x03, 0x55, 0x1d, 0x0f, 0x04, 0x04, 0x03, 0x02, 0x07, 0x80, 0x30, 0x13, 0x06, 0x03, 0x55,
        0x1d, 0x25, 0x04, 0x0c, 0x30, 0x0a, 0x06, 0x08, 0x2b, 0x06, 0x01, 0x05, 0x05, 0x07, 0x03, 0x01,
        0x30, 0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02, 0x03, 0x47, 0x00, 0x30,
        0x44, 0x02, 0x20, 0x49, 0x19, 0x4b, 0x4d, 0x14, 0xd1, 0xfb, 0x87, 0x77, 0xf1, 0xfe, 0x85, 0x49,
        0x61, 0x95, 0xd6, 0x1a, 0x66, 0x4c, 0xf4, 0xb6, 0xcf, 0x23, 0x8d, 0xe4, 0x86, 0x7a, 0xa5, 0x40,
        0x4a, 0x7e, 0xf4, 0x02, 0x20, 0x47, 0x1f, 0xe5, 0xe2, 0x97, 0x57, 0x8f, 0x52, 0x33, 0x4b, 0x8a,
        0x84, 0x3e, 0x6e, 0xe4, 0xa7, 0x84, 0x54, 0x3f, 0xab, 0xbc, 0xd3, 0xd3, 0x09, 0x28, 0x7d, 0x78,
        0x2f, 0x6a, 0x95, 0xfe, 0x2d,
    };
    static const char kCaPem[] =
        "-----BEGIN CERTIFICATE-----\n"
        "MIIBZDCCAQqgAwIBAgIURgbLqIJJOWwhihJMRVRlh6fLWZ0wCgYIKoZIzj0EAwIw\n"
        "FzEVMBMGA1UEAwwMVk1JQSBVbml0IENBMCAXDTI2MTIxNTA5NDYwOFoYDzIxMjYx\n"
        "MTIxMDk0NjA4WjAXMRUwEwYDVQQDDAxWTUlBIFVuaXQgQ0EwWTATBgcqhkjOPQIB\n"
        "BggqhkjOPQMBBwNCAATqJQXUSJjElwBNLqg5QrhOambcNL5xVcrZWQ4Xwu//KGlp\n"
        "WQW9UUf0Xk99JmrReDm3F6OP6m4XSxrr0uWk8bJIozIwMDAdBgNVHQ4EFgQUeM8b\n"
        "QbEWOxh4gNygDNTVMQPKnxQwDwYDVR0TAQH/BAUwAwEB/zAKBggqhkjOPQQDAgNI\n"
        "ADBFAiACG3jpismMcPM6AaiKjnDna+HHsnpZKaMGOf4SMh+LpgIhAPja52y70jak\n"
        "ugygDbFiwalYA8st+SSmljgD2PtXQmhV\n"
        "-----END CERTIFICATE-----\n";

    // CFAbsoluteTime: 2030-01-01T00:00:00Z (valid) and 2020-01-01T00:00:00Z (not yet valid).
    const double kDateValid = 915148800.0;
    const double kDateBefore = 599529600.0;

    DarwinTrustdState *td = darwin_trustd_create();
    CHECK(td != NULL);

    unsigned char req[4096], rsp[4096];
    int64_t result = 0;
    uint32_t chain_cnt = 0;
    const unsigned char *details = NULL;
    size_t details_len = 0;

    // 1. Untrusted when no system roots and no custom anchors.
    size_t rlen = build_trustd_eval_req(req, sizeof(req), kLeafDer, sizeof(kLeafDer),
                                        kCaDer, sizeof(kCaDer), 0, 1, "trustd.vmia.test", kDateValid);
    CHECK(rlen > 0);
    size_t rn = darwin_trustd_handle_xpc(td, NULL, req, rlen, rsp, sizeof(rsp));
    CHECK(rn > 0);
    CHECK(parse_trustd_reply(rsp, rn, &result, &chain_cnt, &details, &details_len));
    CHECK_EQ(result, 5);
    CHECK(mem_contains(details, details_len, "AnchorTrusted"));

    // 2. Trusted with custom anchor + matching SSLHostname.
    rlen = build_trustd_eval_req(req, sizeof(req), kLeafDer, sizeof(kLeafDer),
                                 kCaDer, sizeof(kCaDer), 1, 0, "trustd.vmia.test", kDateValid);
    CHECK(rlen > 0);
    rn = darwin_trustd_handle_xpc(td, NULL, req, rlen, rsp, sizeof(rsp));
    CHECK(rn > 0);
    CHECK(parse_trustd_reply(rsp, rn, &result, &chain_cnt, &details, &details_len));
    CHECK_EQ(result, 4);
    CHECK_EQ(chain_cnt, 2u);

    // 3. Hostname mismatch must fail with SSLHostname detail.
    rlen = build_trustd_eval_req(req, sizeof(req), kLeafDer, sizeof(kLeafDer),
                                 kCaDer, sizeof(kCaDer), 1, 0, "wrong.vmia.test", kDateValid);
    CHECK(rlen > 0);
    rn = darwin_trustd_handle_xpc(td, NULL, req, rlen, rsp, sizeof(rsp));
    CHECK(rn > 0);
    CHECK(parse_trustd_reply(rsp, rn, &result, &chain_cnt, &details, &details_len));
    CHECK_EQ(result, 5);
    CHECK(mem_contains(details, details_len, "SSLHostname"));

    // 4. verifyDate before NotBefore must fail with TemporalValidity detail.
    rlen = build_trustd_eval_req(req, sizeof(req), kLeafDer, sizeof(kLeafDer),
                                 kCaDer, sizeof(kCaDer), 1, 0, "trustd.vmia.test", kDateBefore);
    CHECK(rlen > 0);
    rn = darwin_trustd_handle_xpc(td, NULL, req, rlen, rsp, sizeof(rsp));
    CHECK(rn > 0);
    CHECK(parse_trustd_reply(rsp, rn, &result, &chain_cnt, &details, &details_len));
    CHECK_EQ(result, 5);
    CHECK(mem_contains(details, details_len, "TemporalValidity"));

    // 5. System roots loaded via PEM allow trust without custom anchors.
    CHECK_EQ(darwin_trustd_add_roots_pem(td, (const unsigned char *)kCaPem, sizeof(kCaPem) - 1), 0);
    rlen = build_trustd_eval_req(req, sizeof(req), kLeafDer, sizeof(kLeafDer),
                                 kCaDer, sizeof(kCaDer), 0, 1, "trustd.vmia.test", kDateValid);
    CHECK(rlen > 0);
    rn = darwin_trustd_handle_xpc(td, NULL, req, rlen, rsp, sizeof(rsp));
    CHECK(rn > 0);
    CHECK(parse_trustd_reply(rsp, rn, &result, &chain_cnt, &details, &details_len));
    CHECK_EQ(result, 4);
    CHECK_EQ(chain_cnt, 2u);

    // 6. trust_settings_copy_data (op 128) returns XML plist data in "status" key.
    DarwinXpcWriter sw = {.buf = req, .cap = sizeof(req)};
    darwin_xpc_write_header(&sw);
    size_t sroot = darwin_xpc_begin_container(&sw, DARWIN_XPC_DICTIONARY, 2u);
    darwin_xpc_write_kv_u64(&sw, "operation", 128u);
    darwin_xpc_write_kv_str(&sw, "domain", "user");
    darwin_xpc_end_container(&sw, sroot, 2u);
    rn = darwin_trustd_handle_xpc(td, NULL, req, sw.pos, rsp, sizeof(rsp));
    CHECK(rn > 16);
    {
        uint32_t cnt = 0;
        size_t pos = 0, end = 0;
        CHECK(darwin_xpc_begin_read_root(rsp, rn, &cnt, &pos, &end));
        CHECK_EQ(cnt, 1u);
        const char *k = darwin_xpc_read_key(rsp, end, &pos);
        CHECK(k && !strcmp(k, "status"));
        const unsigned char *plist = NULL;
        size_t plist_len = 0;
        CHECK(darwin_xpc_read_data(rsp, end, &pos, &plist, &plist_len));
        CHECK(mem_contains(plist, plist_len, "<key>trustList</key>"));
        CHECK(mem_contains(plist, plist_len, "<key>trustVersion</key>"));
    }

    darwin_trustd_destroy(td);
}

static void test_darwin_clonefile_and_sendfile(void) {
    static unsigned char mem_buf[4096] __attribute__((aligned(4096)));
    uint64_t base = (uint64_t)(uintptr_t)mem_buf;
    GuestRegion region = {
        .start = {base}, .size = sizeof(mem_buf), .permissions = GUEST_READ | GUEST_WRITE,
    };
    GuestMemory memory = {.regions = &region, .region_count = 1, .page_size = 4096};

    static KernelTmpFs fs;
    CHECK_EQ(kernel_tmpfs_attach(&fs, NULL, "/"), 0);
    GuestFdTable table;
    guest_fd_table_init(&table);
    KernelFiles files;
    CHECK_EQ(kernel_files_init(&files, &table, GUEST_AARCH64, NULL), 0);
    CHECK(kernel_files_mount(&files, "/", &kernel_tmpfs_ops, &fs, (KernelFsNode){0}, 0) != NULL);

    // Create /src (mode 04750 -> SUID should be cleared on clone -> 0750), /dir, /sym -> /src.
    KernelNewOwner owner = {.uid = 0, .gid = 0};
    KernelPath kp;
    CHECK_EQ(kernel_path_resolve(&files, KERNEL_AT_FDCWD, "/src", KERNEL_PATH_ENTRY, &kp), 0);
    KernelOpened opened = {0};
    CHECK_EQ(kp.mount->ops->open(kp.mount->fs, kp.node, kp.rest,
                                 KOPEN_RDWR | KOPEN_CREAT | KOPEN_EXCL, 0750u, &owner, &opened), 0);
    const char *payload = "clonefile-payload-12345";
    size_t plen = strlen(payload);
    CHECK_EQ(opened.resource.ops->pwrite(opened.resource.metadata, payload, plen, 0), (int64_t)plen);
    if (opened.resource.ops->chmod) CHECK_EQ(opened.resource.ops->chmod(opened.resource.metadata, 04750u), 0);
    int src_fd = guest_fd_add(&table, opened.resource, 0);
    CHECK(src_fd >= 0);
    kernel_path_release(&kp);

    CHECK_EQ(kernel_path_resolve(&files, KERNEL_AT_FDCWD, "/dir", KERNEL_PATH_ENTRY, &kp), 0);
    CHECK_EQ(kp.mount->ops->mkdir(kp.mount->fs, kp.node, kp.rest, 0755u, &owner), 0);
    kernel_path_release(&kp);

    CHECK_EQ(kernel_path_resolve(&files, KERNEL_AT_FDCWD, "/sym", KERNEL_PATH_ENTRY, &kp), 0);
    CHECK_EQ(kp.mount->ops->symlink(kp.mount->fs, "/src", kp.node, kp.rest, &owner), 0);
    kernel_path_release(&kp);

    // Place paths in guest memory.
    const uint64_t a_src = base + 0x000, a_dst = base + 0x040, a_fdst = base + 0x080, a_sym = base + 0x0c0;
    const uint64_t a_sym_clone = base + 0x100, a_sym_follow = base + 0x140, a_dir = base + 0x180, a_dir_dst = base + 0x1c0;
    const uint64_t a_len = base + 0x200;
    strcpy((char *)mem_buf + 0x000, "/src");
    strcpy((char *)mem_buf + 0x040, "/dst");
    strcpy((char *)mem_buf + 0x080, "/fdst");
    strcpy((char *)mem_buf + 0x0c0, "/sym");
    strcpy((char *)mem_buf + 0x100, "/sym_clone");
    strcpy((char *)mem_buf + 0x140, "/sym_follow");
    strcpy((char *)mem_buf + 0x180, "/dir");
    strcpy((char *)mem_buf + 0x1c0, "/dir_dst");

    // 1. clonefileat regular file -> copies data, preserves mode without SUID/SGID.
    CHECK_EQ(kernel_files_clonefileat(&files, &memory, KERNEL_AT_FDCWD, a_src, KERNEL_AT_FDCWD, a_dst, 0), 0);
    KernelStat st = {0};
    CHECK_EQ(kernel_files_stat_at(&files, &memory, KERNEL_AT_FDCWD, a_dst, 0, &st, NULL), 0);
    CHECK_EQ(st.size, (int64_t)plen);
    CHECK_EQ(st.mode & 07777u, 0750u);

    // 2. Destination already exists -> -EEXIST.
    CHECK_EQ(kernel_files_clonefileat(&files, &memory, KERNEL_AT_FDCWD, a_src, KERNEL_AT_FDCWD, a_dst, 0),
             -LINUX_EEXIST);

    // 3. fclonefileat via open fd -> copies data without moving fd offset.
    GuestFileDescription *sf = guest_fd_acquire(&table, src_fd);
    CHECK(sf != NULL);
    CHECK_EQ(guest_file_resource(sf)->ops->lseek(guest_file_resource(sf)->metadata, 5, 0), 5);
    CHECK_EQ(kernel_files_clonefileat(&files, &memory, src_fd, 0, KERNEL_AT_FDCWD, a_fdst, 0), 0);
    CHECK_EQ(guest_file_resource(sf)->ops->lseek(guest_file_resource(sf)->metadata, 0, 1), 5);
    guest_file_release(sf);
    CHECK_EQ(kernel_files_stat_at(&files, &memory, KERNEL_AT_FDCWD, a_fdst, 0, &st, NULL), 0);
    CHECK_EQ(st.size, (int64_t)plen);

    // 4. CLONE_NOFOLLOW clones symlink itself; without it, clones symlink target.
    CHECK_EQ(kernel_files_clonefileat(&files, &memory, KERNEL_AT_FDCWD, a_sym, KERNEL_AT_FDCWD, a_sym_clone,
                                      KERNEL_CLONE_NOFOLLOW), 0);
    CHECK_EQ(kernel_files_stat_at(&files, &memory, KERNEL_AT_FDCWD, a_sym_clone, 0x100 /* AT_SYMLINK_NOFOLLOW */, &st, NULL), 0);
    CHECK_EQ(st.mode & 0170000u, 0120000u); // S_IFLNK
    CHECK_EQ(kernel_files_clonefileat(&files, &memory, KERNEL_AT_FDCWD, a_sym, KERNEL_AT_FDCWD, a_sym_follow, 0), 0);
    CHECK_EQ(kernel_files_stat_at(&files, &memory, KERNEL_AT_FDCWD, a_sym_follow, 0x100 /* AT_SYMLINK_NOFOLLOW */, &st, NULL), 0);
    CHECK_EQ(st.mode & 0170000u, 0100000u); // S_IFREG
    CHECK_EQ(st.size, (int64_t)plen);

    // 5. Directory clone -> -EOPNOTSUPP; invalid flags -> -EINVAL.
    CHECK_EQ(kernel_files_clonefileat(&files, &memory, KERNEL_AT_FDCWD, a_dir, KERNEL_AT_FDCWD, a_dir_dst, 0),
             -LINUX_EOPNOTSUPP);
    CHECK_EQ(kernel_files_clonefileat(&files, &memory, KERNEL_AT_FDCWD, a_src, KERNEL_AT_FDCWD, a_dir_dst, 0x8000u),
             -LINUX_EINVAL);

    // 6. Darwin sendfile(reg -> reg) returns -ENOTSOCK and zeroes *len (libuv copyfile fallback).
    uint64_t open_args[6] = {(uint64_t)(int64_t)KERNEL_AT_FDCWD, a_dst, KOPEN_WRONLY, 0, 0, 0};
    int dst_fd = (int)kernel_files_openat(&files, &memory, open_args, 0);
    CHECK(dst_fd >= 0);
    int64_t sf_len = (int64_t)plen;
    memcpy(mem_buf + 0x200, &sf_len, sizeof(sf_len));
    uint64_t sf_args[6] = {(uint64_t)src_fd, (uint64_t)dst_fd, 0, a_len, 0, 0};
    CHECK_EQ(kernel_files_sendfile_bsd(&files, &memory, sf_args), -LINUX_ENOTSOCK);
    memcpy(&sf_len, mem_buf + 0x200, sizeof(sf_len));
    CHECK_EQ(sf_len, 0);

    kernel_files_release(&files);
    guest_fd_table_close_all(&table);
    kernel_current = NULL;
}

static void test_darwin_psynch_fairshare_pregrants(void) {
    TestInstance test;
    darwin_instance_start(&test, 42);
    KernelTask *task = &test.task;
    CHECK_EQ(kernel_darwin_attach(task->process), 0);
    DarwinHost host = {0};
    const uint64_t mutex_addr = 0x100000;
    const uint64_t fair_share = 0x40;
    // Two concurrent unlocks reach the kernel before either waiter enters psynch_mutexwait:
    // drop 1 grants ticket 0x100 (ugen=0x000 + 0x100), drop 2 grants ticket 0x200 (ugen=0x100 + 0x100).
    uint64_t drop1[8] = {mutex_addr, 0x200, 0x000, 0, fair_share, 0, 0, 0};
    uint64_t drop2[8] = {mutex_addr, 0x300, 0x100, 0, fair_share, 0, 0, 0};
    CHECK_EQ(darwin_mutex_wait_or_drop(task, &host, drop1, 1), 0);
    CHECK_EQ(darwin_mutex_wait_or_drop(task, &host, drop2, 1), 0);
    // Earlier waiter (ticket 0x100) must immediately match its preserved pre-grant instead of sleeping forever.
    uint64_t wait1[8] = {mutex_addr, 0x100, 0x000, 0, fair_share, 0, 0, 0};
    uint64_t wait2[8] = {mutex_addr, 0x200, 0x100, 0, fair_share, 0, 0, 0};
    CHECK_EQ(darwin_mutex_wait_or_drop(task, &host, wait1, 0), (int64_t)(0x100 | 3));
    CHECK_EQ(darwin_mutex_wait_or_drop(task, &host, wait2, 0), (int64_t)(0x200 | 3));
    kernel_darwin_detach(task->process);
    kernel_local_instance_destroy(&test.local);
    kernel_current = NULL;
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
    test_darwin_home_wallpaper_seed();
    test_darwin_pasteboard();
    test_darwin_xpc_bundle_discovery();
    test_darwin_trustd();
    test_darwin_clonefile_and_sendfile();
    test_darwin_psynch_fairshare_pregrants();
    return check_result();
}
