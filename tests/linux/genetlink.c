// Generic netlink's controller (NETLINK_GENERIC, nlctrl) as Linux answers it: a family by name and
// by id, a family no kernel has (as nl80211 is where there is no cfg80211), malformed and
// unknown requests, a dump of every family, two requests in one datagram. Prints what it finds,
// the same natively and under vmia (tests/linux/run.sh compares them).
#include <errno.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int fd;
static unsigned char reply[65536];

static size_t put_attr(unsigned char *at, unsigned short type, const void *value, unsigned short size) {
    struct nlattr attr = {.nla_len = NLA_HDRLEN + size, .nla_type = type};
    memcpy(at, &attr, sizeof(attr));
    memcpy(at + NLA_HDRLEN, value, size);
    return NLA_ALIGN(attr.nla_len);
}

// One request: header, genlmsghdr, attributes.
static size_t build(unsigned char *buf, unsigned short type, unsigned short flags, unsigned seq, unsigned char cmd,
                    const char *name, int id) {
    struct nlmsghdr *h = (struct nlmsghdr *)buf;
    memset(buf, 0, NLMSG_HDRLEN + GENL_HDRLEN);
    h->nlmsg_type = type;
    h->nlmsg_flags = flags;
    h->nlmsg_seq = seq;
    struct genlmsghdr *g = NLMSG_DATA(h);
    g->cmd = cmd;
    g->version = 1;
    size_t len = NLMSG_HDRLEN + GENL_HDRLEN;
    if (name) len += put_attr(buf + len, CTRL_ATTR_FAMILY_NAME, name, (unsigned short)(strlen(name) + 1));
    if (id >= 0) {
        unsigned short value = (unsigned short)id;
        len += put_attr(buf + len, CTRL_ATTR_FAMILY_ID, &value, 2);
    }
    h->nlmsg_len = (unsigned)len;
    return len;
}

static void send_request(const void *buf, size_t len) {
    struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
    if (sendto(fd, buf, len, 0, (struct sockaddr *)&kernel, sizeof(kernel)) != (ssize_t)len) {
        printf("send failed errno=%d\n", errno);
        exit(1);
    }
}

// Describes a NEWFAMILY message.
static void family(const struct nlmsghdr *h) {
    const struct genlmsghdr *g = NLMSG_DATA(h);
    const unsigned char *pos = (const unsigned char *)g + GENL_HDRLEN, *end = (const unsigned char *)h + h->nlmsg_len;
    char name[32] = "";
    unsigned id = 0, version = 0, hdrsize = 99, getfamily = 0, notify = 0;
    while (pos + NLA_HDRLEN <= end) {
        const struct nlattr *a = (const void *)pos;
        const unsigned char *v = pos + NLA_HDRLEN;
        if (a->nla_type == CTRL_ATTR_FAMILY_NAME) snprintf(name, sizeof(name), "%s", (const char *)v);
        if (a->nla_type == CTRL_ATTR_FAMILY_ID) id = *(const unsigned short *)v;
        if (a->nla_type == CTRL_ATTR_VERSION) version = *(const unsigned *)v;
        if (a->nla_type == CTRL_ATTR_HDRSIZE) hdrsize = *(const unsigned *)v;
        if (a->nla_type == CTRL_ATTR_OPS || a->nla_type == CTRL_ATTR_MCAST_GROUPS) {
            const unsigned char *one = v, *last = pos + a->nla_len;
            while (one + NLA_HDRLEN <= last) {
                const struct nlattr *o = (const void *)one;
                const unsigned char *in = one + NLA_HDRLEN, *stop = one + o->nla_len;
                unsigned op = 0, flags = 0, group = 0;
                const char *group_name = "";
                while (in + NLA_HDRLEN <= stop) {
                    const struct nlattr *f = (const void *)in;
                    const void *fv = in + NLA_HDRLEN;
                    if (a->nla_type == CTRL_ATTR_OPS && f->nla_type == CTRL_ATTR_OP_ID) op = *(const unsigned *)fv;
                    if (a->nla_type == CTRL_ATTR_OPS && f->nla_type == CTRL_ATTR_OP_FLAGS) flags = *(const unsigned *)fv;
                    if (a->nla_type == CTRL_ATTR_MCAST_GROUPS && f->nla_type == CTRL_ATTR_MCAST_GRP_ID)
                        group = *(const unsigned *)fv;
                    if (a->nla_type == CTRL_ATTR_MCAST_GROUPS && f->nla_type == CTRL_ATTR_MCAST_GRP_NAME)
                        group_name = fv;
                    in += NLA_ALIGN(f->nla_len);
                }
                if (op == CTRL_CMD_GETFAMILY) getfamily = flags & (GENL_CMD_CAP_DO | GENL_CMD_CAP_DUMP);
                if (!strcmp(group_name, "notify")) notify = group;
                one += NLA_ALIGN(o->nla_len);
            }
        }
        pos += NLA_ALIGN(a->nla_len);
    }
    printf("family %s cmd=%u id=%u version=%u hdrsize=%u getfamily=%#x notify=%u\n", name, g->cmd, id, version,
               hdrsize, getfamily, notify);
}

// Reads replies until the acknowledgement or NLMSG_DONE of `seq`, printing what they are.
static void answers(unsigned seq, int single) {
    for (;;) {
        ssize_t n = recv(fd, reply, sizeof(reply), 0);
        if (n < 0) {
            printf("recv errno=%d\n", errno);
            exit(1);
        }
        for (struct nlmsghdr *h = (void *)reply; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
            if (h->nlmsg_seq != seq) {
                printf("unexpected seq %u\n", h->nlmsg_seq);
                continue;
            }
            if (h->nlmsg_type == NLMSG_ERROR) {
                const struct nlmsgerr *e = NLMSG_DATA(h);
                printf("seq %u error %d\n", seq, e->error);
                return;
            }
            if (h->nlmsg_type == NLMSG_DONE) {
                printf("seq %u done %d\n", seq, *(const int *)NLMSG_DATA(h));
                return;
            }
            if (h->nlmsg_type != GENL_ID_CTRL) continue;
            const struct genlmsghdr *g = NLMSG_DATA(h);
            const struct nlattr *a = (const void *)((const unsigned char *)g + GENL_HDRLEN);
            // A dump prints nlctrl alone: the host has families the instance does not.
            if (single || !strcmp((const char *)a + NLA_HDRLEN, "nlctrl")) family(h);
            if (single) return;
        }
    }
}

int main(void) {
    fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
    if (fd < 0) {
        printf("socket errno=%d\n", errno);
        return 1;
    }
    unsigned char buf[512];
    size_t len;
    // By name, acknowledged: the family, then the acknowledgement.
    len = build(buf, GENL_ID_CTRL, NLM_F_REQUEST | NLM_F_ACK, 1, CTRL_CMD_GETFAMILY, "nlctrl", -1);
    send_request(buf, len);
    answers(1, 1);
    answers(1, 1);
    // By id.
    len = build(buf, GENL_ID_CTRL, NLM_F_REQUEST, 2, CTRL_CMD_GETFAMILY, NULL, GENL_ID_CTRL);
    send_request(buf, len);
    answers(2, 1);
    // A family the kernel does not have, by name and by id; neither; an unknown command; an unknown
    // family's message; one too short for its genlmsghdr.
    len = build(buf, GENL_ID_CTRL, NLM_F_REQUEST, 3, CTRL_CMD_GETFAMILY, "nofamily0", -1);
    send_request(buf, len);
    answers(3, 1);
    len = build(buf, GENL_ID_CTRL, NLM_F_REQUEST, 4, CTRL_CMD_GETFAMILY, NULL, 0x7ff0);
    send_request(buf, len);
    answers(4, 1);
    len = build(buf, GENL_ID_CTRL, NLM_F_REQUEST, 5, CTRL_CMD_GETFAMILY, NULL, -1);
    send_request(buf, len);
    answers(5, 1);
    len = build(buf, GENL_ID_CTRL, NLM_F_REQUEST, 6, 99, "nlctrl", -1);
    send_request(buf, len);
    answers(6, 1);
    len = build(buf, 0x7ff0, NLM_F_REQUEST, 7, 1, NULL, -1);
    send_request(buf, len);
    answers(7, 1);
    len = build(buf, GENL_ID_CTRL, NLM_F_REQUEST, 8, CTRL_CMD_GETFAMILY, NULL, -1);
    ((struct nlmsghdr *)buf)->nlmsg_len = NLMSG_HDRLEN + 2;
    send_request(buf, NLMSG_HDRLEN + 4);
    answers(8, 1);
    // A dump of every family: nlctrl among them, then NLMSG_DONE.
    len = build(buf, GENL_ID_CTRL, NLM_F_REQUEST | NLM_F_DUMP, 9, CTRL_CMD_GETFAMILY, NULL, -1);
    send_request(buf, len);
    answers(9, 0);
    // Two requests in one datagram: each answered, in order.
    len = build(buf, GENL_ID_CTRL, NLM_F_REQUEST | NLM_F_ACK, 10, CTRL_CMD_GETFAMILY, "nlctrl", -1);
    size_t second = build(buf + len, GENL_ID_CTRL, NLM_F_REQUEST, 11, CTRL_CMD_GETFAMILY, "nofamily0", -1);
    send_request(buf, len + second);
    answers(10, 1);
    answers(10, 1);
    answers(11, 1);
    puts("PASSED");
    return 0;
}
