// NETLINK_GENERIC (refactor/10-network.md, "Generic netlink"): the families of the instance's
// kernel, by name and id, and their controller, nlctrl (GENL_ID_CTRL), which answers
// CTRL_CMD_GETFAMILY by name or id and dumps every family, as Linux's net/netlink/genetlink.c does.
// A family the instance does not have (nl80211, taskstats, ...) is ENOENT, as Linux answers for one
// that is not registered. A family is one entry of `families`: what it answers is its operations.

#include "core/net/netlink_message.h"
#include "core/linux_errno.h"

#include <stdint.h>
#include <string.h>

enum {
    GENL_HEADER = 4, GENL_NAMSIZ = 16, GENL_ID_CTRL = KNL_MIN_TYPE,
    CTRL_CMD_NEWFAMILY = 1, CTRL_CMD_GETFAMILY = 3,
    CTRL_ATTR_FAMILY_ID = 1, CTRL_ATTR_FAMILY_NAME = 2, CTRL_ATTR_VERSION = 3, CTRL_ATTR_HDRSIZE = 4,
    CTRL_ATTR_MAXATTR = 5, CTRL_ATTR_OPS = 6, CTRL_ATTR_MCAST_GROUPS = 7, CTRL_ATTR_MAX = 10,
    CTRL_ATTR_OP_ID = 1, CTRL_ATTR_OP_FLAGS = 2,
    CTRL_ATTR_MCAST_GRP_NAME = 1, CTRL_ATTR_MCAST_GRP_ID = 2,
    GENL_ADMIN_PERM = 1, GENL_CMD_CAP_DO = 2, GENL_CMD_CAP_DUMP = 4, GENL_CMD_CAP_HASPOL = 8,
};

typedef struct {
    uint8_t cmd, version, reserved[2];
} GenlHeader;
_Static_assert(sizeof(GenlHeader) == GENL_HEADER, "Linux genlmsghdr");

typedef struct GenlFamily GenlFamily;
// A request of a family: its attributes (after the family's own header) in `attrs`, by type, NULL
// for those absent; the request's header. 0, a negative errno, or KNL_DUMPED.
typedef struct {
    const KernelNlHeader *header;
    const GenlHeader *genl;
    const uint8_t *attrs[CTRL_ATTR_MAX + 1];
    uint16_t sizes[CTRL_ATTR_MAX + 1];
} GenlRequest;

typedef struct {
    uint8_t cmd;
    uint32_t flags; // GENL_ADMIN_PERM, GENL_CMD_CAP_*: what CTRL_ATTR_OP_FLAGS reports
    int (*doit)(KernelNlOutput *out, const GenlRequest *request);
    int (*dumpit)(KernelNlOutput *out, const GenlRequest *request);
} GenlOp;

struct GenlFamily {
    const char *name;
    uint16_t id;
    uint32_t version, hdrsize, maxattr;
    const GenlOp *ops;
    unsigned op_count;
    const char *const *groups; // multicast groups, numbered from first_group
    unsigned group_count;
    uint32_t first_group;
};

static const GenlFamily ctrl_family;
// The instance's families, in id order. A family is added here, with its own operations.
static const GenlFamily *const families[] = {&ctrl_family};
enum { FAMILY_COUNT = sizeof(families) / sizeof(families[0]) };

static const GenlFamily *family_by_id(unsigned id) {
    for (unsigned i = 0; i < FAMILY_COUNT; i++)
        if (families[i]->id == id) return families[i];
    return NULL;
}

static const GenlFamily *family_by_name(const char *name) {
    for (unsigned i = 0; i < FAMILY_COUNT; i++)
        if (!strcmp(families[i]->name, name)) return families[i];
    return NULL;
}

// ctrl_fill_info: CTRL_CMD_NEWFAMILY with the family's name, id, version, header size, attribute
// count, operations and multicast groups.
static void fill_family(KernelNlOutput *out, const GenlFamily *family, uint32_t seq, uint16_t flags) {
    GenlHeader genl = {.cmd = CTRL_CMD_NEWFAMILY, .version = (uint8_t)ctrl_family.version};
    size_t start = knl_begin(out, GENL_ID_CTRL, flags, seq, &genl, sizeof(genl));
    knl_string(out, CTRL_ATTR_FAMILY_NAME, family->name);
    knl_u16(out, CTRL_ATTR_FAMILY_ID, family->id);
    knl_u32(out, CTRL_ATTR_VERSION, family->version);
    knl_u32(out, CTRL_ATTR_HDRSIZE, family->hdrsize);
    knl_u32(out, CTRL_ATTR_MAXATTR, family->maxattr);
    if (family->op_count) {
        size_t ops = knl_nest(out, CTRL_ATTR_OPS);
        for (unsigned i = 0; i < family->op_count; i++) {
            const GenlOp *op = &family->ops[i];
            uint32_t op_flags = op->flags | (op->doit ? GENL_CMD_CAP_DO : 0) | (op->dumpit ? GENL_CMD_CAP_DUMP : 0);
            size_t one = knl_nest(out, (uint16_t)(i + 1));
            knl_u32(out, CTRL_ATTR_OP_ID, op->cmd);
            knl_u32(out, CTRL_ATTR_OP_FLAGS, op_flags);
            knl_nest_end(out, one);
        }
        knl_nest_end(out, ops);
    }
    if (family->group_count) {
        size_t groups = knl_nest(out, CTRL_ATTR_MCAST_GROUPS);
        for (unsigned i = 0; i < family->group_count; i++) {
            size_t one = knl_nest(out, (uint16_t)(i + 1));
            knl_u32(out, CTRL_ATTR_MCAST_GRP_ID, family->first_group + i);
            knl_string(out, CTRL_ATTR_MCAST_GRP_NAME, family->groups[i]);
            knl_nest_end(out, one);
        }
        knl_nest_end(out, groups);
    }
    knl_end(out, start);
}

// ctrl_getfamily: by CTRL_ATTR_FAMILY_ID, or by CTRL_ATTR_FAMILY_NAME, which wins when both are
// given. Neither is EINVAL; a family the instance does not have, ENOENT.
static int ctrl_getfamily(KernelNlOutput *out, const GenlRequest *request) {
    const GenlFamily *family = NULL;
    int error = -LINUX_EINVAL;
    if (request->attrs[CTRL_ATTR_FAMILY_ID]) {
        uint16_t id;
        memcpy(&id, request->attrs[CTRL_ATTR_FAMILY_ID], sizeof(id));
        family = family_by_id(id);
        error = -LINUX_ENOENT;
    }
    if (request->attrs[CTRL_ATTR_FAMILY_NAME]) {
        family = family_by_name((const char *)request->attrs[CTRL_ATTR_FAMILY_NAME]);
        error = -LINUX_ENOENT;
    }
    if (!family) return error;
    fill_family(out, family, request->header->seq, 0);
    return 0;
}

static int ctrl_dumpfamily(KernelNlOutput *out, const GenlRequest *request) {
    for (unsigned i = 0; i < FAMILY_COUNT; i++) fill_family(out, families[i], request->header->seq, KNL_F_MULTI);
    knl_done(out, request->header->seq, 0);
    return KNL_DUMPED;
}

static const GenlOp ctrl_ops[] = {
    {CTRL_CMD_GETFAMILY, GENL_CMD_CAP_HASPOL, ctrl_getfamily, ctrl_dumpfamily},
};
static const char *const ctrl_groups[] = {"notify"};
static const GenlFamily ctrl_family = {
    .name = "nlctrl", .id = GENL_ID_CTRL, .version = 2, .hdrsize = 0, .maxattr = CTRL_ATTR_MAX,
    .ops = ctrl_ops, .op_count = sizeof(ctrl_ops) / sizeof(ctrl_ops[0]),
    .groups = ctrl_groups, .group_count = 1, .first_group = GENL_ID_CTRL,
};

// The controller's attribute policy (ctrl_policy_family): the id a u16, the name a NUL-terminated
// string of at most GENL_NAMSIZ - 1 characters. Attributes the family does not know are ignored, as
// GENL_DONT_VALIDATE_STRICT has them.
static int parse_ctrl(GenlRequest *request, const uint8_t *attrs, size_t size) {
    size_t pos = 0;
    while (size - pos >= KNL_ATTR) {
        uint16_t header[2];
        memcpy(header, attrs + pos, sizeof(header));
        if (header[0] < KNL_ATTR || header[0] > size - pos) return -LINUX_EINVAL;
        unsigned type = header[1] & 0x3fffu, length = header[0] - KNL_ATTR;
        const uint8_t *value = attrs + pos + KNL_ATTR;
        if (type == CTRL_ATTR_FAMILY_ID && length < 2) return -LINUX_ERANGE;
        if (type == CTRL_ATTR_FAMILY_NAME) {
            if (!length || value[length - 1]) return -LINUX_EINVAL;
            if (strlen((const char *)value) > GENL_NAMSIZ - 1) return -LINUX_ERANGE;
        }
        if (type <= CTRL_ATTR_MAX) {
            request->attrs[type] = value;
            request->sizes[type] = (uint16_t)length;
        }
        pos += knl_align(header[0]);
    }
    return 0;
}

int kernel_genl_request(struct Instance *instance, KernelNlOutput *out, const KernelNlHeader *header,
                        const uint8_t *payload, size_t size) {
    (void)instance;
    const GenlFamily *family = family_by_id(header->type);
    if (!family) return -LINUX_ENOENT;
    if (size < GENL_HEADER + family->hdrsize) return -LINUX_EINVAL;
    GenlRequest request = {.header = header, .genl = (const GenlHeader *)payload};
    const GenlOp *op = NULL;
    for (unsigned i = 0; i < family->op_count; i++)
        if (family->ops[i].cmd == request.genl->cmd) op = &family->ops[i];
    if (!op) return -LINUX_EOPNOTSUPP;
    int dump = (header->flags & KNL_F_DUMP) == KNL_F_DUMP;
    if (dump ? !op->dumpit : !op->doit) return -LINUX_EOPNOTSUPP;
    if (family == &ctrl_family) {
        size_t skip = GENL_HEADER + family->hdrsize;
        int error = parse_ctrl(&request, payload + skip, size - skip);
        if (error && !dump) return error;
    }
    return dump ? op->dumpit(out, &request) : op->doit(out, &request);
}
