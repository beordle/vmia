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
    return check_result();
}
