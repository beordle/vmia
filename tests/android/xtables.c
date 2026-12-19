// Exercise Linux's native 64-bit libiptc wire layout, without a dependency on the guest tools.
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <linux/netfilter_ipv4/ip_tables.h>
#include <linux/netfilter_ipv6/ip6_tables.h>
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s errno=%d\n", __LINE__, #x, errno); return 1; } } while (0)
#define QUOTA "/proc/net/xt_quota/testBytes"
static long remaining(void) {
    FILE *f = fopen(QUOTA, "r");
    if (!f) return -1;
    long n;
    int ok = fscanf(f, "%ld", &n);
    fclose(f);
    return ok == 1 ? n : -1;
}

struct rule {
    unsigned char entry[sizeof(struct ipt_entry)];
    unsigned char mark_match[sizeof(struct xt_entry_match)];
    uint32_t mark, mask;
    unsigned char invert, padding[7];
    unsigned char match[sizeof(struct xt_entry_match)];
    char name[15];
    unsigned char flags;
    uint64_t quota, reserved;
    struct xt_standard_target target;
};

// A second table references the same name. Its initial value must not reset the live value.
static int ipv6_reference(const struct rule *rule) {
    int fd = socket(AF_INET6, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_RAW);
    CHECK(fd >= 0);
    struct ip6t_getinfo info = {.name = "filter"};
    socklen_t len = sizeof(info);
    CHECK(!getsockopt(fd, IPPROTO_IPV6, IP6T_SO_GET_INFO, &info, &len));
    CHECK(info.num_entries == (rule ? 4 : 5));
    len = sizeof(struct ip6t_get_entries) + info.size;
    struct ip6t_get_entries *get = calloc(1, len);
    CHECK(get);
    strcpy(get->name, "filter");
    get->size = info.size;
    CHECK(!getsockopt(fd, IPPROTO_IPV6, IP6T_SO_GET_ENTRIES, get, &len));
    unsigned off = info.hook_entry[NF_INET_LOCAL_OUT];
    unsigned extra = sizeof(struct ip6t_entry) + sizeof(*rule) - sizeof(rule->entry);
    unsigned insert = rule ? extra : 0, remove = rule ? 0 : extra;
    len = sizeof(struct ip6t_replace) + info.size + insert - remove;
    struct ip6t_replace *set = calloc(1, len);
    CHECK(set);
    struct xt_counters old[5];
    strcpy(set->name, "filter");
    set->valid_hooks = info.valid_hooks;
    set->size = len - sizeof(*set);
    set->num_entries = rule ? 5 : 4;
    set->num_counters = info.num_entries;
    set->counters = old;
    memcpy(set->hook_entry, info.hook_entry, sizeof(info.hook_entry));
    memcpy(set->underflow, info.underflow, sizeof(info.underflow));
    set->underflow[NF_INET_LOCAL_OUT] = off + insert;
    unsigned char *dst = (void *)set->entries, *src = (void *)get->entrytable;
    memcpy(dst, src, off);
    if (rule) {
        struct ip6t_entry *entry = (void *)(dst + off);
        entry->next_offset = extra;
        entry->target_offset = extra - sizeof(rule->target);
        memcpy(dst + off + sizeof(*entry), (const char *)rule + sizeof(rule->entry), extra - sizeof(*entry));
        struct xt_standard_target *jump = (void *)(dst + off + entry->target_offset);
        jump->verdict = off + extra;
    }
    memcpy(dst + off + insert, src + off + remove, info.size - off - remove);
    CHECK(!setsockopt(fd, IPPROTO_IPV6, IP6T_SO_SET_REPLACE, set, len));
    free(set);
    free(get);
    close(fd);
    return 0;
}

int main(void) {
    int fd = socket(AF_INET, SOCK_RAW | SOCK_CLOEXEC, IPPROTO_RAW);
    CHECK(fd >= 0);
    struct ipt_getinfo raw = {.name = "raw"};
    socklen_t rlen = sizeof(raw);
    CHECK(!getsockopt(fd, IPPROTO_IP, IPT_SO_GET_INFO, &raw, &rlen));
    CHECK(raw.valid_hooks == 9 && raw.num_entries == 3);
    CHECK(raw.hook_entry[NF_INET_PRE_ROUTING] == 0 && raw.hook_entry[NF_INET_LOCAL_OUT] > 0);
    struct ipt_getinfo mangle = {.name = "mangle"};
    socklen_t mlen = sizeof(mangle);
    CHECK(!getsockopt(fd, IPPROTO_IP, IPT_SO_GET_INFO, &mangle, &mlen));
    CHECK(mangle.valid_hooks == 31 && mangle.num_entries == 6);
    for (int i = 0; i < 5; ++i) {
        CHECK(mangle.hook_entry[i] == mangle.underflow[i]);
        if (i) CHECK(mangle.hook_entry[i] > mangle.hook_entry[i-1]);
    }
    struct ipt_getinfo info = {.name = "filter"};
    socklen_t len = sizeof(info);
    CHECK(!getsockopt(fd, IPPROTO_IP, IPT_SO_GET_INFO, &info, &len));
    CHECK(info.valid_hooks == 14 && info.num_entries == 4);
    size_t size = sizeof(struct ipt_get_entries) + info.size;
    struct ipt_get_entries *get = calloc(1, size);
    CHECK(get);
    strcpy(get->name, "filter");
    get->size = info.size;
    len = size;
    CHECK(!getsockopt(fd, IPPROTO_IP, IPT_SO_GET_ENTRIES, get, &len));
    struct rule rule = {.name = "testBytes", .flags = 1, .quota = 9};
    unsigned offset = info.hook_entry[NF_INET_LOCAL_OUT];
    struct ipt_entry *entry = (void *)rule.entry;
    struct xt_entry_match *match = (void *)rule.match;
    struct xt_entry_match *selector = (void *)rule.mark_match;
    selector->u.user.match_size = offsetof(struct rule, match) - sizeof(rule.entry);
    strcpy(selector->u.user.name, "mark");
    selector->u.user.revision = 1;
    rule.mark = 0x1200;
    rule.mask = 0xff00;
    entry->target_offset = offsetof(struct rule, target);
    entry->next_offset = sizeof(rule);
    match->u.user.match_size = entry->target_offset - offsetof(struct rule, match);
    strcpy(match->u.user.name, "quota2");
    match->u.user.revision = 3;
    rule.target.target.u.user.target_size = sizeof(rule.target);
    rule.target.verdict = offset + sizeof(rule);
    struct xt_counters old[5] = {0};
    size = sizeof(struct ipt_replace) + info.size + sizeof(rule);
    struct ipt_replace *set = calloc(1, size);
    CHECK(set);
    strcpy(set->name, info.name);
    set->valid_hooks = info.valid_hooks;
    set->num_entries = info.num_entries;
    set->size = info.size;
    memcpy(set->hook_entry, info.hook_entry, sizeof(info.hook_entry));
    memcpy(set->underflow, info.underflow, sizeof(info.underflow));
    set->counters = old;
    set->num_counters = info.num_entries;
    set->num_entries++;
    set->size += sizeof(rule);
    set->underflow[NF_INET_LOCAL_OUT] += sizeof(rule);
    unsigned char *dst = (void *)set->entries, *src = (void *)get->entrytable;
    memcpy(dst, src, offset);
    memcpy(dst + offset, &rule, sizeof(rule));
    memcpy(dst + offset + sizeof(rule), src + offset, info.size - offset);
    CHECK(!setsockopt(fd, IPPROTO_IP, IPT_SO_SET_REPLACE, set, size));
    CHECK(remaining() == 9);
    CHECK(setsockopt(fd, IPPROTO_IP, IPT_SO_SET_REPLACE, set, size) < 0 && errno == EAGAIN);
    int events = socket(AF_NETLINK, SOCK_RAW | SOCK_NONBLOCK, NETLINK_NFLOG);
    struct sockaddr_nl listener = {.nl_family = AF_NETLINK, .nl_groups = 1};
    CHECK(events >= 0 && !bind(events, (void *)&listener, sizeof(listener)));
    int enabled = 1;
    CHECK(!setsockopt(events, SOL_SOCKET, SO_PASSCRED, &enabled, sizeof(enabled)));
    int tx = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(9000), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(tx >= 0 && sendto(tx, "a", 1, 0, (void *)&addr, sizeof(addr)) == 1 && remaining() == 9);
    uint32_t mark = 0x1234;
    CHECK(!setsockopt(tx, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)));
    CHECK(sendto(tx, "hello", 5, 0, (void *)&addr, sizeof(addr)) == 5);
    CHECK(remaining() == 4);
    size_t rawsize = sizeof(struct ipt_get_entries) + raw.size;
    struct ipt_get_entries *rawtable = calloc(1, rawsize);
    CHECK(rawtable);
    strcpy(rawtable->name, "raw");
    rawtable->size = raw.size;
    rlen = rawsize;
    CHECK(!getsockopt(fd, IPPROTO_IP, IPT_SO_GET_ENTRIES, rawtable, &rlen));
    struct ipt_entry *output = (void *)((char *)rawtable->entrytable + raw.hook_entry[NF_INET_LOCAL_OUT]);
    CHECK(output->counters.pcnt == 2 && output->counters.bcnt == 6);

    CHECK(!ipv6_reference(&rule) && remaining() == 4);
    int tx6 = socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_in6 to6 = {.sin6_family = AF_INET6, .sin6_port = htons(9000), .sin6_addr = IN6ADDR_LOOPBACK_INIT};
    CHECK(tx6 >= 0 && !setsockopt(tx6, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)));
    CHECK(sendto(tx6, "v6", 2, 0, (void *)&to6, sizeof(to6)) == 2 && remaining() == 2);
    close(tx6);
    // A libiptc commit replaces the whole table and then restores the carried counters.
    set->num_counters = 5;
    CHECK(!setsockopt(fd, IPPROTO_IP, IPT_SO_SET_REPLACE, set, size));
    CHECK(remaining() == 2 && old[3].pcnt == 2 && old[3].bcnt == 6);
    size_t add_size = sizeof(struct xt_counters_info) + sizeof(old);
    struct xt_counters_info *add = calloc(1, add_size);
    CHECK(add);
    strcpy(add->name, "filter");
    add->num_counters = 5;
    memcpy(add->counters, old, sizeof(old));
    CHECK(!setsockopt(fd, IPPROTO_IP, IPT_SO_SET_ADD_COUNTERS, add, add_size));
    free(add);
    int q = open(QUOTA, O_WRONLY);
    CHECK(q >= 0 && write(q, "3\n", 2) == 2 && remaining() == 3);
    CHECK(sendto(tx, "hello", 5, 0, (void *)&addr, sizeof(addr)) == 5 && remaining() == 0);
    _Alignas(8) unsigned char event[256], control[CMSG_SPACE(sizeof(struct ucred))];
    struct iovec io = {.iov_base = event, .iov_len = sizeof(event)};
    struct msghdr message = {.msg_name = &listener, .msg_namelen = sizeof(listener),
                             .msg_iov = &io, .msg_iovlen = 1, .msg_control = control,
                             .msg_controllen = CMSG_LEN(sizeof(struct ucred))};
    CHECK(recvmsg(events, &message, MSG_PEEK) == 208 && !(message.msg_flags & MSG_CTRUNC));
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    CHECK(header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_CREDENTIALS);
    struct ucred *cred = (void *)CMSG_DATA(header);
    CHECK(!cred->pid && !cred->uid && !cred->gid);
    message.msg_controllen = sizeof(control);
    CHECK(recvmsg(events, &message, 0) == 208 && message.msg_controllen == sizeof(control));
    CHECK(!listener.nl_pid && listener.nl_groups == 1 && ((struct nlmsghdr *)event)->nlmsg_type == 112);
    uint32_t hook;
    memcpy(&hook, event + NLMSG_HDRLEN + 24, sizeof(hook));
    CHECK(hook == NF_INET_LOCAL_OUT);
    CHECK(!strcmp((char *)event + 16 + 44, "lo") && !strcmp((char *)event + 16 + 72, "testBytes"));
    CHECK(sendto(tx, "x", 1, 0, (void *)&addr, sizeof(addr)) == 1 && remaining() == 0);
    CHECK(recv(events, event, sizeof(event), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    struct xt_standard_target *jump = (void *)(dst + offset + entry->target_offset);
    jump->verdict = offset;
    CHECK(setsockopt(fd, IPPROTO_IP, IPT_SO_SET_REPLACE, set, size) < 0 && errno == ELOOP);
    // A verdict Linux takes but the instance cannot keep: there is no queue to hand a packet to.
    jump->verdict = -NF_QUEUE - 1;
    CHECK(setsockopt(fd, IPPROTO_IP, IPT_SO_SET_REPLACE, set, size) < 0 && errno == EOPNOTSUPP);
    jump->verdict = rule.target.verdict;
    ((struct ipt_entry *)(dst + offset))->next_offset = 0;
    CHECK(setsockopt(fd, IPPROTO_IP, IPT_SO_SET_REPLACE, set, size) < 0 && errno == EINVAL);
    CHECK(remaining() == 0);
    strcpy(set->name, info.name);
    set->valid_hooks = info.valid_hooks;
    set->num_entries = info.num_entries;
    set->size = info.size;
    memcpy(set->hook_entry, info.hook_entry, sizeof(info.hook_entry));
    memcpy(set->underflow, info.underflow, sizeof(info.underflow));
    memcpy(dst, src, info.size);
    CHECK(!setsockopt(fd, IPPROTO_IP, IPT_SO_SET_REPLACE, set, sizeof(*set) + info.size));
    CHECK(old[2].pcnt == 2 && old[2].bcnt == 6);
    CHECK(old[3].pcnt == 4 && old[3].bcnt == 12);
    CHECK(remaining() == 0 && !ipv6_reference(NULL));
    CHECK(remaining() == -1 && errno == ENOENT);
    set->num_counters = info.num_entries;
    set->num_entries++;
    set->size += sizeof(rule);
    set->underflow[NF_INET_LOCAL_OUT] += sizeof(rule);
    memcpy(dst + offset, &rule, sizeof(rule));
    memcpy(dst + offset + sizeof(rule), src + offset, info.size - offset);
    CHECK(!setsockopt(fd, IPPROTO_IP, IPT_SO_SET_REPLACE, set, size));
    CHECK(write(q, "7", 1) < 0 && errno == ENOENT && remaining() == 9);
    // Share the live filter quota with raw PREROUTING. The notification must
    // retain the hook that consumed it even after traversal advances to INPUT.
    strcpy(set->name, raw.name);
    set->valid_hooks = raw.valid_hooks;
    set->num_counters = raw.num_entries;
    set->num_entries = raw.num_entries + 1;
    set->size = raw.size + sizeof(rule);
    memcpy(set->hook_entry, raw.hook_entry, sizeof(raw.hook_entry));
    memcpy(set->underflow, raw.underflow, sizeof(raw.underflow));
    set->underflow[NF_INET_PRE_ROUTING] += sizeof(rule);
    set->hook_entry[NF_INET_LOCAL_OUT] += sizeof(rule);
    set->underflow[NF_INET_LOCAL_OUT] += sizeof(rule);
    rule.target.verdict = sizeof(rule);
    rule.mark = 0;
    rule.quota = 100;
    memcpy(dst, &rule, sizeof(rule));
    memcpy(dst + sizeof(rule), rawtable->entrytable, raw.size);
    free(rawtable);
    CHECK(!setsockopt(fd, IPPROTO_IP, IPT_SO_SET_REPLACE, set, sizeof(*set) + set->size));
    CHECK(remaining() == 9);
    int rx = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(rx >= 0 && !bind(rx, (void *)&addr, sizeof(addr)));
    mark = 0;
    CHECK(!setsockopt(tx, SOL_SOCKET, SO_MARK, &mark, sizeof(mark)));
    CHECK(sendto(tx, "0123456789", 10, 0, (void *)&addr, sizeof(addr)) == 10);
    CHECK(recv(rx, event, sizeof(event), MSG_DONTWAIT) == 10 && remaining() == 0);
    CHECK(recv(events, event, sizeof(event), MSG_DONTWAIT) == 208);
    memcpy(&hook, event + NLMSG_HDRLEN + 24, sizeof(hook));
    CHECK(hook == NF_INET_PRE_ROUTING && !strcmp((char *)event + NLMSG_HDRLEN + 28, "lo"));
    close(rx);
    CHECK(!setuid(10001));
    CHECK(socket(AF_INET, SOCK_RAW, IPPROTO_RAW) < 0 && errno == EPERM);
    len = sizeof(info);
    CHECK(getsockopt(fd, IPPROTO_IP, IPT_SO_GET_INFO, &info, &len) < 0 && errno == EPERM);
    CHECK(open(QUOTA, O_WRONLY) < 0 && errno == EACCES);
    close(events);
    free(set);
    free(get);
    close(q);
    close(tx);
    close(fd);
    puts("xtables quota lifecycle passed");
    return 0;
}
