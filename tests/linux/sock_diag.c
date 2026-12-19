// NETLINK_SOCK_DIAG's inet_diag as Linux answers it, about sockets this program makes on
// 127.0.0.1: a TCP listener, a connection to it and the connection it accepted, a bound UDP socket
// and one connected to it. Dumps with a states filter, a port in the request, filter bytecode;
// the lookup of one socket; errors (bad bytecode, an unknown protocol, a socket that is not there,
// SOCK_DESTROY). Ports are printed by role (L the listener's, C the client's, U the bound UDP
// socket's, V the connected one's, K a listener of a child process's): the same natively and under vmia (tests/linux/run.sh compares).
#include <arpa/inet.h>
#include <errno.h>
#include <linux/inet_diag.h>
#include <linux/netlink.h>
#include <linux/sock_diag.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int nl;
static unsigned short ports[5];
static const char roles[] = "LCUVK";
static ino_t inodes[8];
static int inode_count;

static unsigned short port_of(int fd) {
    struct sockaddr_in a;
    socklen_t len = sizeof(a);
    if (getsockname(fd, (struct sockaddr *)&a, &len)) exit(2);
    return ntohs(a.sin_port);
}

static void note(int fd) {
    struct stat st;
    if (!fstat(fd, &st)) inodes[inode_count++] = st.st_ino;
}

static const char *role(unsigned short port) {
    static char other[2][8];
    static int which;
    for (int i = 0; i < 5; i++)
        if (port == ports[i]) {
            which ^= 1;
            other[which][0] = roles[i];
            other[which][1] = 0;
            return other[which];
        }
    return port ? "?" : "0";
}

static int ours(unsigned short port) {
    for (int i = 0; i < 5; i++)
        if (port == ports[i]) return 1;
    return 0;
}

static void request(unsigned short type, unsigned short flags, unsigned seq, const struct inet_diag_req_v2 *r,
                    const void *bytecode, unsigned short size) {
    unsigned char buf[512];
    struct nlmsghdr *h = (void *)buf;
    memset(buf, 0, sizeof(buf));
    h->nlmsg_type = type;
    h->nlmsg_flags = flags;
    h->nlmsg_seq = seq;
    memcpy(NLMSG_DATA(h), r, sizeof(*r));
    unsigned len = NLMSG_HDRLEN + NLMSG_ALIGN(sizeof(*r));
    if (bytecode) {
        struct nlattr attr = {.nla_len = NLA_HDRLEN + size, .nla_type = INET_DIAG_REQ_BYTECODE};
        memcpy(buf + len, &attr, sizeof(attr));
        memcpy(buf + len + NLA_HDRLEN, bytecode, size);
        len += NLA_ALIGN(attr.nla_len);
    }
    h->nlmsg_len = len;
    struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
    if (sendto(nl, buf, len, 0, (struct sockaddr *)&kernel, sizeof(kernel)) != (ssize_t)len) {
        printf("send errno=%d\n", errno);
        exit(1);
    }
}

// The replies to `seq`, ours sorted by the order they print in, until DONE or an error.
static void answers(const char *what, unsigned seq) {
    static unsigned char buf[65536];
    char lines[16][160];
    int count = 0;
    for (;;) {
        ssize_t n = recv(nl, buf, sizeof(buf), 0);
        if (n < 0) {
            printf("%s: recv errno=%d\n", what, errno);
            exit(1);
        }
        for (struct nlmsghdr *h = (void *)buf; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
            if (h->nlmsg_seq != seq) continue;
            if (h->nlmsg_type == NLMSG_ERROR || h->nlmsg_type == NLMSG_DONE) {
                for (int i = 0; i < count; i++)
                    for (int j = i + 1; j < count; j++)
                        if (strcmp(lines[i], lines[j]) > 0) {
                            char t[160];
                            strcpy(t, lines[i]);
                            strcpy(lines[i], lines[j]);
                            strcpy(lines[j], t);
                        }
                for (int i = 0; i < count; i++) printf("%s: %s\n", what, lines[i]);
                int error = *(const int *)NLMSG_DATA(h);
                printf("%s: %s %d\n", what, h->nlmsg_type == NLMSG_DONE ? "done" : "error", error);
                return;
            }
            const struct inet_diag_msg *m = NLMSG_DATA(h);
            unsigned short sport = ntohs(m->id.idiag_sport), dport = ntohs(m->id.idiag_dport);
            // Ours at both ends (or not connected): an ephemeral port of ours may also be the local
            // port of another program's connection, one in TIME_WAIT to another peer among them.
            if (!ours(sport) || (dport && !ours(dport)) || m->idiag_family != AF_INET) continue;
            char src[16], dst[16];
            inet_ntop(AF_INET, m->id.idiag_src, src, sizeof(src));
            inet_ntop(AF_INET, m->id.idiag_dst, dst, sizeof(dst));
            int known = 0;
            for (int i = 0; i < inode_count; i++) known |= inodes[i] == m->idiag_inode;
            int shutdown = -1;
            const unsigned char *pos = (const unsigned char *)m + NLMSG_ALIGN(sizeof(*m));
            const unsigned char *end = (const unsigned char *)h + h->nlmsg_len;
            while (pos + NLA_HDRLEN <= end) {
                const struct nlattr *a = (const void *)pos;
                if (a->nla_type == INET_DIAG_SHUTDOWN) shutdown = pos[NLA_HDRLEN];
                pos += NLA_ALIGN(a->nla_len);
            }
            if (count < 16)
                snprintf(lines[count++], sizeof(lines[0]), "state=%u %s:%s %s:%s uid=%s inode=%s shutdown=%d%s",
                         m->idiag_state, src, role(sport), dst, role(dport), m->idiag_uid == getuid() ? "ok" : "?",
                         known ? "ok" : "?", shutdown, h->nlmsg_flags & NLM_F_MULTI ? " multi" : "");
        }
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    nl = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_SOCK_DIAG);
    if (nl < 0) {
        printf("socket errno=%d\n", errno);
        return 1;
    }
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int listener = socket(AF_INET, SOCK_STREAM, 0), client = socket(AF_INET, SOCK_STREAM, 0);
    int bound = socket(AF_INET, SOCK_DGRAM, 0), connected = socket(AF_INET, SOCK_DGRAM, 0);
    if (bind(listener, (struct sockaddr *)&local, sizeof(local)) || listen(listener, 4)) return 2;
    struct sockaddr_in to = local;
    to.sin_port = htons(ports[0] = port_of(listener));
    if (connect(client, (struct sockaddr *)&to, sizeof(to))) return 3;
    int accepted = accept(listener, NULL, NULL);
    if (accepted < 0) return 4;
    ports[1] = port_of(client);
    if (bind(bound, (struct sockaddr *)&local, sizeof(local))) return 5;
    to.sin_port = htons(ports[2] = port_of(bound));
    if (connect(connected, (struct sockaddr *)&to, sizeof(to))) return 6;
    ports[3] = port_of(connected);
    note(listener);
    note(client);
    note(accepted);
    note(bound);
    note(connected);

    struct inet_diag_req_v2 r = {.sdiag_family = AF_INET, .sdiag_protocol = IPPROTO_TCP, .idiag_states = ~0u};
    request(SOCK_DIAG_BY_FAMILY, NLM_F_REQUEST | NLM_F_DUMP, 1, &r, NULL, 0);
    answers("tcp all", 1);
    r.idiag_states = 1u << 10; // TCP_LISTEN
    request(SOCK_DIAG_BY_FAMILY, NLM_F_REQUEST | NLM_F_DUMP, 2, &r, NULL, 0);
    answers("tcp listen", 2);
    r.idiag_states = 1u << 1; // TCP_ESTABLISHED
    request(SOCK_DIAG_BY_FAMILY, NLM_F_REQUEST | NLM_F_DUMP, 3, &r, NULL, 0);
    answers("tcp established", 3);
    r.idiag_states = ~0u;
    r.id.idiag_sport = htons(ports[0]);
    request(SOCK_DIAG_BY_FAMILY, NLM_F_REQUEST | NLM_F_DUMP, 4, &r, NULL, 0);
    answers("tcp sport L", 4);
    r.id.idiag_sport = 0;

    // Bytecode: source port in [C, C]; then destination host 127.0.0.1 port L.
    struct {
        struct inet_diag_bc_op ge, ge_arg, le, le_arg;
    } range = {{INET_DIAG_BC_S_GE, 8, 20}, {0, 0, ports[1]}, {INET_DIAG_BC_S_LE, 8, 12}, {0, 0, ports[1]}};
    request(SOCK_DIAG_BY_FAMILY, NLM_F_REQUEST | NLM_F_DUMP, 5, &r, &range, sizeof(range));
    answers("tcp bytecode sport C", 5);
    struct {
        struct inet_diag_bc_op op;
        struct { unsigned char family, prefix_len; int port; } cond;
        unsigned addr;
    } host = {{INET_DIAG_BC_D_COND, 16, 20}, {AF_INET, 32, ports[0]}, htonl(INADDR_LOOPBACK)};
    request(SOCK_DIAG_BY_FAMILY, NLM_F_REQUEST | NLM_F_DUMP, 6, &r, &host, sizeof(host));
    answers("tcp bytecode dst 127.0.0.1:L", 6);
    struct inet_diag_bc_op bad = {99, 4, 8};
    request(SOCK_DIAG_BY_FAMILY, NLM_F_REQUEST | NLM_F_DUMP, 7, &r, &bad, sizeof(bad));
    answers("tcp bad bytecode", 7);
    struct inet_diag_bc_op jump = {INET_DIAG_BC_JMP, 4, 12};
    request(SOCK_DIAG_BY_FAMILY, NLM_F_REQUEST | NLM_F_DUMP, 8, &r, &jump, sizeof(jump));
    answers("tcp jump past the end", 8);

    // One socket: the client's connection, by its names; one that is not there.
    struct inet_diag_req_v2 one = {.sdiag_family = AF_INET, .sdiag_protocol = IPPROTO_TCP};
    one.id.idiag_sport = htons(ports[1]);
    one.id.idiag_dport = htons(ports[0]);
    one.id.idiag_src[0] = one.id.idiag_dst[0] = htonl(INADDR_LOOPBACK);
    one.id.idiag_cookie[0] = one.id.idiag_cookie[1] = INET_DIAG_NOCOOKIE;
    request(SOCK_DIAG_BY_FAMILY, NLM_F_REQUEST | NLM_F_ACK, 9, &one, NULL, 0);
    answers("tcp lookup C", 9); // the socket, then the acknowledgement
    one.id.idiag_dport = htons(1);
    request(SOCK_DIAG_BY_FAMILY, NLM_F_REQUEST, 10, &one, NULL, 0);
    answers("tcp lookup missing", 10);
    // SOCK_DESTROY of a socket that is not there: ENOENT where the kernel has
    // CONFIG_INET_DIAG_DESTROY, EOPNOTSUPP where it has not (vmia's).
    request(SOCK_DESTROY, NLM_F_REQUEST, 11, &one, NULL, 0);
    {
        unsigned char buf[256];
        ssize_t n = recv(nl, buf, sizeof(buf), 0);
        const struct nlmsghdr *h = (const void *)buf;
        int error = n > 0 && h->nlmsg_type == NLMSG_ERROR ? ((const struct nlmsgerr *)NLMSG_DATA(h))->error : 1;
        printf("destroy: %s\n", error == -ENOENT || error == -EOPNOTSUPP ? "refused" : "?");
    }

    r.sdiag_protocol = IPPROTO_UDP;
    request(SOCK_DIAG_BY_FAMILY, NLM_F_REQUEST | NLM_F_DUMP, 12, &r, NULL, 0);
    answers("udp all", 12);
    r.idiag_states = 1u << 1;
    request(SOCK_DIAG_BY_FAMILY, NLM_F_REQUEST | NLM_F_DUMP, 13, &r, NULL, 0);
    answers("udp established", 13);
    r.sdiag_protocol = 99;
    request(SOCK_DIAG_BY_FAMILY, NLM_F_REQUEST | NLM_F_DUMP, 14, &r, NULL, 0);
    answers("protocol 99", 14);
    // shutdown(SHUT_WR) of the client: its peer, the accepted socket, has the FIN.
    shutdown(client, SHUT_WR);
    char byte;
    if (read(accepted, &byte, 1) != 0) return 7;
    r.sdiag_protocol = IPPROTO_TCP;
    r.idiag_states = 1u << 8; // TCP_CLOSE_WAIT
    request(SOCK_DIAG_BY_FAMILY, NLM_F_REQUEST | NLM_F_DUMP, 15, &r, NULL, 0);
    answers("tcp close-wait", 15);
    // A listener another process holds, which this one has never had.
    int ready[2], done[2];
    if (pipe(ready) || pipe(done)) return 8;
    pid_t child = fork();
    if (!child) {
        close(done[1]);
        int other = socket(AF_INET, SOCK_STREAM, 0);
        if (bind(other, (struct sockaddr *)&local, sizeof(local)) || listen(other, 1)) _exit(1);
        unsigned short port = port_of(other);
        if (write(ready[1], &port, sizeof(port)) != sizeof(port)) _exit(1);
        char wait;
        _exit(read(done[0], &wait, 1) < 0);
    }
    if (read(ready[0], &ports[4], sizeof(ports[4])) != sizeof(ports[4])) return 9;
    r.idiag_states = ~0u;
    r.id.idiag_sport = htons(ports[4]);
    request(SOCK_DIAG_BY_FAMILY, NLM_F_REQUEST | NLM_F_DUMP, 16, &r, NULL, 0);
    answers("tcp child's listener", 16);
    close(done[1]);
    waitpid(child, NULL, 0);
    puts("PASSED");
    return 0;
}
