#include "abi/darwin/bootstrap.h"
#include "check.h"

#include <string.h>

// libxpc's system-domain lookup has no port descriptor. All scalar values are
// little-endian UInt64. The dictionary includes a zero lookup-handle.
int main(void) {
    enum { BOOTSTRAP = 0x108 };
    struct {
        DarwinMachHeader header;
        uint32_t magic, version, dict, length, entries;
        char handle_key[8];
        uint32_t handle[3];
        char flags_key[8];
        uint32_t flags[3];
        char name_key[8];
        uint32_t string, bytes;
        char name[12];
        char type_key[8];
        uint32_t type[3];
        char lookup_key[16];
        uint32_t lookup[3];
    } req = {
        .header = {.bits = 0x131513, .size = sizeof(req), .remote_port = BOOTSTRAP, .id = 0x40000324},
        .magic = 0x40585043, .version = 5, .dict = 0xf000,
        .length = sizeof(req) - sizeof(DarwinMachHeader) - 16, .entries = 5,
        .handle_key = "handle", .handle = {0x4000, 0, 0},
        .flags_key = "flags", .flags = {0x4000, 8, 0},
        .name_key = "name", .string = 0x9000, .bytes = sizeof("org.example"), .name = "org.example",
        .type_key = "type", .type = {0x4000, 1, 0},
        .lookup_key = "lookup-handle", .lookup = {0x4000, 0, 0},
    };
    const char *name = NULL;
    uint32_t user = UINT32_MAX;
    CHECK(darwin_bootstrap_request(&req, sizeof(req), BOOTSTRAP, &name, &user));
    CHECK(name && !strcmp(name, "org.example"));
    for (size_t n = 0; n < sizeof(req); ++n)
        CHECK(!darwin_bootstrap_request(&req, n, BOOTSTRAP, &name, &user));
    req.lookup[1] = 1;
    CHECK(!darwin_bootstrap_request(&req, sizeof(req), BOOTSTRAP, &name, &user));
    req.lookup[1] = 0;
    CHECK_EQ(user, 0);
    req.handle[1] = 501;
    CHECK(!darwin_bootstrap_request(&req, sizeof(req), BOOTSTRAP, &name, &user));
    req.type[1] = 2;
    CHECK(darwin_bootstrap_request(&req, sizeof(req), BOOTSTRAP, &name, &user));
    CHECK_EQ(user, 501);
    req.handle[2] = 1;
    CHECK(!darwin_bootstrap_request(&req, sizeof(req), BOOTSTRAP, &name, &user));
    req.handle[1] = req.handle[2] = 0;
    CHECK(!darwin_bootstrap_request(&req, sizeof(req), BOOTSTRAP, &name, &user));
    req.type[1] = 7;
    CHECK(darwin_bootstrap_request(&req, sizeof(req), BOOTSTRAP, &name, &user));
    CHECK_EQ(user, 0);
    req.handle[1] = 501;
    CHECK(!darwin_bootstrap_request(&req, sizeof(req), BOOTSTRAP, &name, &user));
    req.handle[1] = 0;
    req.type[1] = 9;
    CHECK(!darwin_bootstrap_request(&req, sizeof(req), BOOTSTRAP, &name, &user));
    req.type[1] = 1;
    req.header.bits |= 0x80000000u;
    CHECK(!darwin_bootstrap_request(&req, sizeof(req), BOOTSTRAP, &name, &user));
    unsigned char message[DARWIN_BOOTSTRAP_MESSAGE_MAX];
    size_t size = darwin_bootstrap_check_in_reply(message, 11, 22, 33);
    DarwinMachHeader header;
    memcpy(&header, message, sizeof(header));
    CHECK_EQ(size, 124);
    CHECK_EQ(header.size, 72);
    CHECK_EQ(header.local_port, 11);
    CHECK_EQ(header.id, 0x20000000);
    uint32_t words[31];
    memcpy(words, message, sizeof(words));
    CHECK_EQ(words[6], 1);
    CHECK_EQ(words[7], 33);
    CHECK_EQ(words[9], 16u << 16); // receive right
    CHECK_EQ(words[17], 0x15000); // XPC_MACH_RECEIVE
    CHECK_EQ(words[20], 22);

    // XPC_CONNECTION_MACH_SERVICE_LISTENER check-in (0x40000325, type=6, handle=0).
    struct {
        DarwinMachHeader header;
        uint32_t magic, version, dict, length, entries;
        char handle_key[8];
        uint32_t handle[3];
        char flags_key[8];
        uint32_t flags[3];
        char name_key[8];
        uint32_t string, bytes;
        char name[12];
        char type_key[8];
        uint32_t type[3];
    } xci = {
        .header = {.bits = 0x131513, .size = sizeof(xci), .remote_port = BOOTSTRAP, .id = DARWIN_BOOTSTRAP_XPC_CHECK_IN},
        .magic = 0x40585043, .version = 5, .dict = 0xf000,
        .length = sizeof(xci) - sizeof(DarwinMachHeader) - 16, .entries = 4,
        .handle_key = "handle", .handle = {0x4000, 0, 0},
        .flags_key = "flags", .flags = {0x4000, 0, 0},
        .name_key = "name", .string = 0x9000, .bytes = sizeof("org.example"), .name = "org.example",
        .type_key = "type", .type = {0x4000, 6, 0},
    };
    name = NULL;
    user = UINT32_MAX;
    CHECK(darwin_bootstrap_request(&xci, sizeof(xci), BOOTSTRAP, &name, &user));
    CHECK(name && !strcmp(name, "org.example"));
    CHECK_EQ(user, 0);
    xci.handle[1] = 501;
    CHECK(!darwin_bootstrap_request(&xci, sizeof(xci), BOOTSTRAP, &name, &user));
    xci.handle[1] = 0;
    xci.type[1] = 1;
    CHECK(!darwin_bootstrap_request(&xci, sizeof(xci), BOOTSTRAP, &name, &user));

    // bootstrap_register / bootstrap_register2 (2 port descriptors: domain-port + service port).
    struct {
        DarwinMachHeader header;
        uint32_t desc_count;
        uint32_t d0[3], d1[3];
        uint32_t magic, version, dict, length, entries;
        char domain_key[12];
        uint32_t domain_type;
        char port_key[8];
        uint32_t port_type;
        char name_key[8];
        uint32_t string, bytes;
        char name[12];
        char type_key[8];
        uint32_t type[3];
    } reg = {
        .header = {.bits = 0x80131513u, .size = sizeof(reg), .remote_port = BOOTSTRAP, .id = DARWIN_BOOTSTRAP_REGISTER},
        .desc_count = 2,
        .d0 = {BOOTSTRAP, 0, 19u << 16},
        .d1 = {0x203, 0, 19u << 16},
        .magic = 0x40585043, .version = 5, .dict = 0xf000,
        .length = sizeof(reg) - 52 - 16, .entries = 4,
        .domain_key = "domain-port", .domain_type = 0xd000,
        .port_key = "port", .port_type = 0xd000,
        .name_key = "name", .string = 0x9000, .bytes = sizeof("org.example"), .name = "org.example",
        .type_key = "type", .type = {0x4000, 7, 0},
    };
    uint32_t reg_port = 0;
    name = NULL;
    CHECK(darwin_bootstrap_register_request(&reg, sizeof(reg), BOOTSTRAP, &name, &reg_port));
    CHECK(name && !strcmp(name, "org.example"));
    CHECK_EQ(reg_port, 0x203);
    reg.header.id = DARWIN_BOOTSTRAP_REGISTER2;
    CHECK(darwin_bootstrap_register_request(&reg, sizeof(reg), BOOTSTRAP, &name, &reg_port));
    CHECK_EQ(reg_port, 0x203);
    size_t rsize_ok = darwin_bootstrap_register_reply(message, 11, 22, 0);
    CHECK(rsize_ok > sizeof(DarwinMachHeader) + 52);
    size_t rsize_err = darwin_bootstrap_register_reply(message, 11, 22, DARWIN_BOOTSTRAP_SERVICE_ACTIVE);
    CHECK(rsize_err > rsize_ok);
    return check_result();
}
