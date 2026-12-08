// The instance's DNS strategies and the rule chain (dns.h).

#include "dns.h"
#include "../linux_errno.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

enum {
    FAKE_TTL = 60,     // a fake address stays valid as long as the table holds its name
    ANSWER_TTL = 300,
    STATEMENT_MAX = 4096,
    TOKENS_MAX = 64,
};

// ---- Strategies ---------------------------------------------------------------------------------

static const char *no_argument(const char *argument, size_t length, KernelDnsParams *params, KernelDnsRules *rules) {
    (void)argument, (void)params, (void)rules;
    return length ? "this action takes no argument" : NULL;
}

static int wants(const KernelDnsQuery *query, int ipv6) {
    return query->type == KERNEL_DNS_ANY || query->type == (ipv6 ? KERNEL_DNS_AAAA : KERNEL_DNS_A);
}

// "ADDRESS/PREFIX": a network of at least 4 addresses, its host bits zero.
static int parse_pool(const char *text, size_t length, KernelDnsPool *pool) {
    const char *slash = memchr(text, '/', length);
    if (!slash) return -1;
    *pool = (KernelDnsPool){.configured = 1};
    if (kernel_net_parse_address(text, (size_t)(slash - text), &pool->base)) return -1;
    pool->ipv6 = !kernel_net_is_ipv4(&pool->base);
    unsigned prefix = 0, digits = 0, width = pool->ipv6 ? 128 : 32;
    for (const char *at = slash + 1; at < text + length; ++at, ++digits) {
        if (*at < '0' || *at > '9' || digits == 3) return -1;
        prefix = prefix * 10 + (unsigned)(*at - '0');
    }
    if (!digits || prefix > width - 2) return -1;
    pool->prefix = (uint8_t)prefix;
    unsigned first = width == 32 ? 96 : 0;
    for (unsigned bit = first + prefix; bit < 128; ++bit)
        if (pool->base.bytes[bit / 8] & (0x80u >> (bit % 8))) return -1;
    return 0;
}

static const char *fake_ip_parse(const char *argument, size_t length, KernelDnsParams *params, KernelDnsRules *rules) {
    (void)params;
    KernelDnsPool pools[2] = {{.configured = 0}};
    if (length) {
        const char *comma = memchr(argument, ',', length);
        size_t first = comma ? (size_t)(comma - argument) : length;
        if (parse_pool(argument, first, &pools[0]) || pools[0].ipv6 ||
            (comma && (parse_pool(comma + 1, length - first - 1, &pools[1]) || !pools[1].ipv6)))
            return "fake-ip takes IPV4/PREFIX[,IPV6/PREFIX], a network of at least 4 addresses with its host bits zero";
    } else if (rules->pools[0].configured) {
        return NULL; // the pools another rule set
    } else {
        static const uint8_t benchmark[4] = {198, 18, 0, 0}; // RFC 2544's 198.18.0.0/15
        pools[0] = (KernelDnsPool){.base = kernel_net_ipv4(benchmark), .prefix = 15, .configured = 1};
    }
    if (rules->pools[0].configured && memcmp(rules->pools, pools, sizeof(pools)))
        return "every fake-ip rule must name the same pools";
    memcpy(rules->pools, pools, sizeof(pools));
    rules->needs_map = 1;
    return NULL;
}

static void fake_ip_decide(const KernelDnsParams *params, const KernelDnsContext *context, const KernelDnsQuery *query,
                           KernelDnsDecision *decision) {
    (void)params;
    decision->verdict = KERNEL_DNS_ANSWER;
    decision->ttl = FAKE_TTL;
    if (!wants(query, 0) && !wants(query, 1)) return; // no data of other types
    KernelDnsMapping mapping = {0};
    memcpy(mapping.name, query->name, sizeof(mapping.name));
    if (!context->map || context->map->apply(context->map, KERNEL_DNS_MAP_ALLOCATE, &mapping)) {
        *decision = (KernelDnsDecision){.verdict = KERNEL_DNS_REFUSE, .rcode = KERNEL_DNS_SERVFAIL};
        return;
    }
    if (wants(query, 0)) decision->addresses[decision->address_count++] = mapping.address;
    if (wants(query, 1) && !kernel_net_address_equal(&mapping.address6, &(KernelNetAddress){{0}}))
        decision->addresses[decision->address_count++] = mapping.address6;
}

static const char *answer_parse(const char *argument, size_t length, KernelDnsParams *params, KernelDnsRules *rules) {
    (void)rules;
    for (size_t start = 0; start <= length;) {
        const char *comma = memchr(argument + start, ',', length - start);
        size_t end = comma ? (size_t)(comma - argument) : length;
        KernelNetAddress address;
        if (params->address_count == KERNEL_DNS_ADDRESSES || kernel_net_parse_address(argument + start, end - start, &address))
            return "answer takes ADDRESS[,ADDRESS]..., at most 16";
        KernelNetAddress *grown = realloc(params->addresses, (params->address_count + 1) * sizeof(*grown));
        if (!grown) return "out of memory";
        params->addresses = grown;
        params->addresses[params->address_count++] = address;
        start = end + 1;
    }
    return NULL;
}

static void answer_decide(const KernelDnsParams *params, const KernelDnsContext *context, const KernelDnsQuery *query,
                          KernelDnsDecision *decision) {
    (void)context;
    decision->verdict = KERNEL_DNS_ANSWER;
    decision->ttl = ANSWER_TTL;
    for (size_t i = 0; i < params->address_count; ++i)
        if (wants(query, !kernel_net_is_ipv4(&params->addresses[i])))
            decision->addresses[decision->address_count++] = params->addresses[i];
}

static void nodata_decide(const KernelDnsParams *params, const KernelDnsContext *context, const KernelDnsQuery *query,
                          KernelDnsDecision *decision) {
    (void)params, (void)context, (void)query;
    decision->verdict = KERNEL_DNS_ANSWER;
    decision->ttl = ANSWER_TTL;
}

static void nxdomain_decide(const KernelDnsParams *params, const KernelDnsContext *context, const KernelDnsQuery *query,
                            KernelDnsDecision *decision) {
    (void)params, (void)context, (void)query;
    decision->verdict = KERNEL_DNS_REFUSE;
    decision->rcode = KERNEL_DNS_NXDOMAIN;
}

static void refuse_decide(const KernelDnsParams *params, const KernelDnsContext *context, const KernelDnsQuery *query,
                          KernelDnsDecision *decision) {
    (void)params, (void)context, (void)query;
    decision->verdict = KERNEL_DNS_REFUSE;
    decision->rcode = KERNEL_DNS_REFUSED;
}

static void forward_decide(const KernelDnsParams *params, const KernelDnsContext *context, const KernelDnsQuery *query,
                           KernelDnsDecision *decision) {
    (void)params, (void)context, (void)query;
    decision->verdict = KERNEL_DNS_FORWARD;
    decision->via = KERNEL_DNS_VIA_ROUTE;
}

// "[SERVER][/udp|/tcp]": the name server a forwarding strategy asks instead of the guest's.
static const char *server_parse(const char *argument, size_t length, KernelDnsParams *params) {
    params->transport = KERNEL_EGRESS_DATAGRAM;
    const char *slash = length ? memchr(argument, '/', length) : NULL;
    size_t server = slash ? (size_t)(slash - argument) : length, suffix = length - server;
    if (suffix == 4 && !memcmp(slash, "/tcp", 4)) params->transport = KERNEL_EGRESS_STREAM;
    else if (suffix && (suffix != 4 || memcmp(slash, "/udp", 4))) return "a name server's transport is /udp or /tcp";
    if (server && kernel_net_parse_endpoint(argument, server, 53, &params->server))
        return "a name server is IPV4[:PORT] or [IPV6][:PORT]";
    return NULL;
}

static const char *remote_parse(const char *argument, size_t length, KernelDnsParams *params, KernelDnsRules *rules) {
    const char *message = server_parse(argument, length, params);
    rules->needs_proxy |= params->transport == KERNEL_EGRESS_STREAM ? KERNEL_DNS_PROXY_STREAM : KERNEL_DNS_PROXY_DATAGRAM;
    return message;
}

static const char *direct_parse(const char *argument, size_t length, KernelDnsParams *params, KernelDnsRules *rules) {
    (void)rules;
    return server_parse(argument, length, params);
}

static void send_decide(const KernelDnsParams *params, KernelDnsVia via, KernelDnsDecision *decision) {
    decision->verdict = params->server.family ? KERNEL_DNS_REWRITE : KERNEL_DNS_FORWARD;
    decision->via = (uint8_t)via;
    decision->transport = params->transport;
    decision->server = params->server;
}

static void remote_decide(const KernelDnsParams *params, const KernelDnsContext *context, const KernelDnsQuery *query,
                          KernelDnsDecision *decision) {
    (void)context, (void)query;
    send_decide(params, KERNEL_DNS_VIA_PROXY, decision);
}

static void direct_decide(const KernelDnsParams *params, const KernelDnsContext *context, const KernelDnsQuery *query,
                          KernelDnsDecision *decision) {
    (void)context, (void)query;
    send_decide(params, KERNEL_DNS_VIA_DIRECT, decision);
}

static const char *alias_parse(const char *argument, size_t length, KernelDnsParams *params, KernelDnsRules *rules) {
    (void)rules;
    uint8_t wire[KERNEL_DNS_TEXT_MAX + 3];
    char *name = length && length <= KERNEL_DNS_TEXT_MAX ? malloc(length + 1) : NULL;
    if (name) {
        memcpy(name, argument, length);
        name[length] = 0;
    }
    if (!name || !kernel_dns_write_name(name, wire, sizeof(wire)) || !wire[0]) {
        free(name);
        return "alias takes a host name";
    }
    params->name = name;
    return NULL;
}

static void alias_decide(const KernelDnsParams *params, const KernelDnsContext *context, const KernelDnsQuery *query,
                         KernelDnsDecision *decision) {
    (void)context, (void)query;
    decision->verdict = KERNEL_DNS_REWRITE;
    memcpy(decision->name, params->name, strlen(params->name) + 1); // at most KERNEL_DNS_TEXT_MAX (alias_parse)
}

static const KernelDnsStrategy fake_ip = {"fake-ip", fake_ip_parse, fake_ip_decide};
static const KernelDnsStrategy answer = {"answer", answer_parse, answer_decide};
static const KernelDnsStrategy nodata = {"nodata", no_argument, nodata_decide};
static const KernelDnsStrategy nxdomain = {"nxdomain", no_argument, nxdomain_decide};
static const KernelDnsStrategy refuse = {"refuse", no_argument, refuse_decide};
static const KernelDnsStrategy forward = {"forward", no_argument, forward_decide};
static const KernelDnsStrategy remote = {"remote", remote_parse, remote_decide};
static const KernelDnsStrategy direct = {"direct", direct_parse, direct_decide};
static const KernelDnsStrategy alias = {"alias", alias_parse, alias_decide};

const KernelDnsStrategy *const kernel_dns_strategies[] = {
    &fake_ip, &answer, &nodata, &nxdomain, &refuse, &forward, &remote, &direct, &alias, NULL,
};

// ---- Rules --------------------------------------------------------------------------------------

static void free_rule(KernelDnsRule *rule) {
    free(rule->pattern);
    free(rule->params.addresses);
    free(rule->params.name);
}

void kernel_dns_rules_free(KernelDnsRules *rules) {
    for (size_t i = 0; i < rules->count; ++i) free_rule(&rules->rules[i]);
    free(rules->rules);
    *rules = (KernelDnsRules){0};
}

const char *kernel_dns_rules_file(const char *setting) {
    static const char prefix[] = "rules:";
    return setting && !strncmp(setting, prefix, sizeof(prefix) - 1) ? setting + sizeof(prefix) - 1 : NULL;
}

const char *kernel_dns_rules_file_wrong(const char *text, size_t size) {
    if (size > KERNEL_DNS_RULES_FILE_MAX) return "larger than 1 MiB";
    return memchr(text, 0, size) ? "not text" : NULL;
}

static int pattern_byte(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '*' || c == '?';
}

// Reads a pattern into lower case; "*" is every name, a trailing dot is dropped.
static char *read_pattern(const char *text, int exact) {
    size_t length = strlen(text);
    if (length > 1 && text[length - 1] == '.') --length;
    if (!length || length > KERNEL_DNS_TEXT_MAX + 1) return NULL;
    char *pattern = malloc(length + 1);
    if (!pattern) return NULL;
    for (size_t i = 0; i < length; ++i) {
        pattern[i] = (char)tolower((unsigned char)text[i]);
        if (!pattern_byte(pattern[i]) || (exact && (pattern[i] == '*' || pattern[i] == '?'))) {
            free(pattern);
            return NULL;
        }
    }
    pattern[length] = 0;
    if (!strcmp(pattern, "*")) pattern[0] = 0;
    if (!strcmp(pattern, ".") || strstr(pattern, "..")) {
        free(pattern);
        return NULL;
    }
    return pattern;
}

static const struct {
    const char *name;
    uint16_t type;
} type_names[] = {
    {"A", 1},    {"NS", 2},   {"CNAME", 5}, {"SOA", 6},   {"PTR", 12},  {"MX", 15},  {"TXT", 16},
    {"AAAA", 28}, {"SRV", 33}, {"SVCB", 64}, {"HTTPS", 65}, {"ANY", 255},
};

// Whether text[0..length) is `word`, in any case.
static int same_word(const char *word, const char *text, size_t length) {
    if (strlen(word) != length) return 0;
    for (size_t i = 0; i < length; ++i)
        if (tolower((unsigned char)word[i]) != tolower((unsigned char)text[i])) return 0;
    return 1;
}

static const char *read_types(const char *text, KernelDnsRule *rule) {
    static const char message[] = "type= takes TYPE[,TYPE]..., at most 8: A, AAAA, MX, ... or a number";
    while (*text) {
        size_t length = strcspn(text, ",");
        uint16_t type = 0;
        for (size_t i = 0; i < sizeof(type_names) / sizeof(*type_names) && !type; ++i)
            if (same_word(type_names[i].name, text, length)) type = type_names[i].type;
        if (!type) {
            unsigned long value = 0;
            for (size_t i = 0; i < length; ++i) {
                if (text[i] < '0' || text[i] > '9' || value > 65535) return message;
                value = value * 10 + (unsigned long)(text[i] - '0');
            }
            if (!length || !value || value > 65535) return message;
            type = (uint16_t)value;
        }
        if (rule->type_count == KERNEL_DNS_RULE_TYPES) return message;
        rule->types[rule->type_count++] = type;
        text += length + (text[length] == ',');
    }
    return rule->type_count ? NULL : message;
}

static const char *add_rule(KernelDnsRules *rules, const KernelDnsRule *rule) {
    if (rules->count == rules->capacity) {
        size_t capacity = rules->capacity ? rules->capacity * 2 : 16;
        KernelDnsRule *grown = realloc(rules->rules, capacity * sizeof(*grown));
        if (!grown) return "out of memory";
        rules->rules = grown;
        rules->capacity = capacity;
    }
    rules->rules[rules->count++] = *rule;
    return NULL;
}

// "ADDRESS NAME...": each name answered with the address, added to the name's earlier hosts line.
static const char *hosts_line(KernelDnsRules *rules, const KernelNetAddress *address, char **names, size_t count) {
    if (!count) return "a hosts line is ADDRESS NAME...";
    for (size_t n = 0; n < count; ++n) {
        char *pattern = read_pattern(names[n], 1);
        if (!pattern || !pattern[0] || pattern[0] == '.') {
            free(pattern);
            return "a hosts line names hosts";
        }
        KernelDnsRule *rule = NULL;
        for (size_t i = 0; i < rules->count && !rule; ++i)
            if (rules->rules[i].hosts && !strcmp(rules->rules[i].pattern, pattern)) rule = &rules->rules[i];
        const char *message = NULL;
        if (rule) {
            free(pattern);
            if (rule->params.address_count == KERNEL_DNS_ADDRESSES) return "a host has at most 16 addresses";
            KernelNetAddress *grown = realloc(rule->params.addresses, (rule->params.address_count + 1) * sizeof(*grown));
            if (!grown) return "out of memory";
            rule->params.addresses = grown;
            grown[rule->params.address_count++] = *address;
            continue;
        }
        KernelDnsRule added = {.pattern = pattern, .hosts = 1, .strategy = &answer};
        added.params.addresses = malloc(sizeof(*address));
        if (!added.params.addresses) message = "out of memory";
        else {
            added.params.addresses[0] = *address;
            added.params.address_count = 1;
            message = add_rule(rules, &added);
        }
        if (message) {
            free_rule(&added);
            return message;
        }
    }
    return NULL;
}

// "cache:N" or "cache:off": the answer cache's size.
static const char *cache_setting(KernelDnsRules *rules, const char *text) {
    static const char message[] = "cache takes a number of entries, 0..1024, or off";
    if (strncmp(text, "cache:", 6)) return message;
    text += 6;
    if (!strcmp(text, "off")) {
        rules->cache_entries = 0;
        return NULL;
    }
    unsigned long value = 0;
    for (const char *at = text; *at; ++at) {
        if (*at < '0' || *at > '9' || value > KERNEL_DNS_CACHE_ENTRIES) return message;
        value = value * 10 + (unsigned long)(*at - '0');
    }
    if (!*text || value > KERNEL_DNS_CACHE_ENTRIES) return message;
    rules->cache_entries = (uint32_t)value;
    return NULL;
}

static const char *statement(KernelDnsRules *rules, char *text) {
    char *tokens[TOKENS_MAX];
    size_t count = 0;
    for (char *at = text + strspn(text, " \t\r"); *at; at += strspn(at, " \t\r")) {
        if (count == TOKENS_MAX) return "a statement has too many words";
        tokens[count++] = at;
        at += strcspn(at, " \t\r");
        if (*at) *at++ = 0;
    }
    if (!count) return NULL;
    KernelNetAddress address;
    if (!kernel_net_parse_address(tokens[0], strlen(tokens[0]), &address))
        return hosts_line(rules, &address, tokens + 1, count - 1);
    if (!strncmp(tokens[count - 1], "cache:", 6) || !strcmp(tokens[count - 1], "cache"))
        return count == 1 ? cache_setting(rules, tokens[0]) : "cache:N is a setting of its own, without a pattern or type";
    KernelDnsRule rule = {0};
    const char *message = NULL;
    for (size_t i = 0; i + 1 < count && !message; ++i) {
        if (!strncmp(tokens[i], "type=", 5)) {
            message = rule.type_count ? "a rule has one type=" : read_types(tokens[i] + 5, &rule);
        } else if (rule.pattern) {
            message = "a rule has one name pattern";
        } else if (!(rule.pattern = read_pattern(tokens[i], 0))) {
            message = "a name pattern is a host name, \".SUFFIX\", or a glob with * and ?";
        }
    }
    const char *action = tokens[count - 1], *colon = strchr(action, ':');
    size_t keyword = colon ? (size_t)(colon - action) : strlen(action);
    for (size_t i = 0; !message && kernel_dns_strategies[i] && !rule.strategy; ++i)
        if (strlen(kernel_dns_strategies[i]->keyword) == keyword && !strncmp(action, kernel_dns_strategies[i]->keyword, keyword))
            rule.strategy = kernel_dns_strategies[i];
    if (!message && !rule.strategy)
        message = "the action is one of fake-ip, answer, nodata, nxdomain, refuse, forward, remote, direct, alias";
    if (!message && !rule.pattern && !(rule.pattern = calloc(1, 1))) message = "out of memory";
    if (!message) message = rule.strategy->parse(colon ? colon + 1 : "", colon ? strlen(colon + 1) : 0, &rule.params, rules);
    if (!message) message = add_rule(rules, &rule);
    if (message) free_rule(&rule);
    return message;
}

const char *kernel_dns_rules_parse(const char *text, KernelDnsRules *rules, unsigned *line) {
    *rules = (KernelDnsRules){.cache_entries = KERNEL_DNS_CACHE_ENTRIES};
    *line = 1;
    char *buffer = malloc(STATEMENT_MAX);
    if (!buffer) return "out of memory";
    const char *message = NULL;
    for (const char *at = text ? text : ""; *at && !message;) {
        size_t length = 0;
        unsigned start = *line;
        for (; *at && *at != '\n' && *at != ';'; ++at) {
            if (*at == '#') {
                at += strcspn(at, "\n");
                break;
            }
            if (length + 1 == STATEMENT_MAX) {
                message = "a statement is too long";
                break;
            }
            buffer[length++] = *at;
        }
        if (message) break;
        if (*at == '\n') ++*line;
        if (*at) ++at;
        buffer[length] = 0;
        if ((message = statement(rules, buffer))) *line = start;
    }
    free(buffer);
    if (message) kernel_dns_rules_free(rules);
    return message;
}

// ---- Matching -----------------------------------------------------------------------------------

// Whether `name` matches the glob `pattern` as a whole: '*' any run of characters, '?' one.
static int glob(const char *pattern, const char *name) {
    const char *star = NULL, *resume = NULL;
    while (*name) {
        if (*pattern == '?' || *pattern == *name) {
            ++pattern;
            ++name;
        } else if (*pattern == '*') {
            star = pattern++;
            resume = name;
        } else if (star) {
            pattern = star + 1;
            name = ++resume;
        } else {
            return 0;
        }
    }
    while (*pattern == '*') ++pattern;
    return !*pattern;
}

static int name_matches(const char *pattern, const char *name) {
    if (!pattern[0]) return 1;
    if (pattern[0] == '.') {
        size_t suffix = strlen(pattern + 1), length = strlen(name);
        return (length == suffix && !strcmp(name, pattern + 1)) ||
               (length > suffix + 1 && name[length - suffix - 1] == '.' && !strcmp(name + length - suffix, pattern + 1));
    }
    if (strpbrk(pattern, "*?")) return glob(pattern, name);
    return !strcmp(pattern, name);
}

const KernelDnsRule *kernel_dns_match(const KernelDnsRules *rules, const KernelDnsQuery *query) {
    char name[KERNEL_DNS_TEXT_MAX + 1];
    size_t length = strnlen(query->name, KERNEL_DNS_TEXT_MAX);
    for (size_t i = 0; i < length; ++i) name[i] = (char)tolower((unsigned char)query->name[i]);
    name[length] = 0;
    for (size_t i = 0; i < rules->count; ++i) {
        const KernelDnsRule *rule = &rules->rules[i];
        int typed = !rule->type_count;
        for (unsigned t = 0; t < rule->type_count && !typed; ++t) typed = rule->types[t] == query->type;
        if (typed && name_matches(rule->pattern, name)) return rule;
    }
    return NULL;
}

// ---- The chain applied to a query message -----------------------------------------------------------

static void reply(KernelDnsOutcome *outcome, const KernelDnsAnswer *answer, KernelEgressTransport transport,
                  uint8_t *out, size_t capacity) {
    size_t limit = transport == KERNEL_EGRESS_DATAGRAM ? outcome->query.udp_size : 65535;
    outcome->action = KERNEL_DNS_REPLY;
    outcome->size = kernel_dns_encode(&outcome->query, answer, out, capacity < limit ? capacity : limit);
    if (!outcome->size) outcome->action = KERNEL_DNS_DROP; // not even the question fits
}

void kernel_dns_resolve(const KernelDnsRules *rules, const KernelDnsContext *context, const uint8_t *message,
                        size_t size, const KernelNetEndpoint *server, KernelEgressTransport transport,
                        uint8_t *out, size_t capacity, KernelDnsOutcome *outcome) {
    *outcome = (KernelDnsOutcome){.action = KERNEL_DNS_PASS};
    int parsed = kernel_dns_parse_query(message, size, &outcome->query);
    if (parsed < 0) {
        outcome->action = KERNEL_DNS_DROP;
        return;
    }
    if (parsed) {
        reply(outcome, &(KernelDnsAnswer){.rcode = (uint8_t)parsed}, transport, out, capacity);
        return;
    }
    if (outcome->query.qclass != KERNEL_DNS_IN) return; // CHAOS and the rest: no rule is about them
    // Follow rewrites to other names; each becomes a CNAME of the answer.
    char aliases[KERNEL_DNS_CHAIN_MAX][KERNEL_DNS_TEXT_MAX + 1];
    size_t alias_count = 0;
    KernelDnsQuery current = outcome->query;
    KernelDnsDecision *decision = &outcome->decision;
    for (;;) {
        *decision = (KernelDnsDecision){.verdict = KERNEL_DNS_FORWARD, .via = KERNEL_DNS_VIA_ROUTE};
        if ((outcome->rule = kernel_dns_match(rules, &current)))
            outcome->rule->strategy->decide(&outcome->rule->params, context, &current, decision);
        if (decision->verdict != KERNEL_DNS_REWRITE || !decision->name[0]) break;
        if (alias_count == KERNEL_DNS_CHAIN_MAX) {
            *decision = (KernelDnsDecision){.verdict = KERNEL_DNS_REFUSE, .rcode = KERNEL_DNS_SERVFAIL};
            break;
        }
        memcpy(aliases[alias_count++], decision->name, sizeof(decision->name));
        memcpy(current.name, decision->name, sizeof(current.name));
    }
    KernelDnsAnswer answer = {.ttl = decision->ttl, .aliases = aliases, .alias_count = alias_count,
                              .addresses = decision->addresses, .address_count = decision->address_count};
    switch (decision->verdict) {
    case KERNEL_DNS_ANSWER: reply(outcome, &answer, transport, out, capacity); return;
    case KERNEL_DNS_REFUSE:
        answer.rcode = decision->rcode;
        answer.address_count = 0;
        reply(outcome, &answer, transport, out, capacity);
        return;
    case KERNEL_DNS_FORWARD:
    case KERNEL_DNS_REWRITE:
        if (alias_count) {
            // The answer would be the other name's; a reply naming it is not read back here.
            reply(outcome, &(KernelDnsAnswer){.rcode = KERNEL_DNS_SERVFAIL}, transport, out, capacity);
            return;
        }
        if (decision->verdict == KERNEL_DNS_FORWARD && decision->via == KERNEL_DNS_VIA_ROUTE) return; // PASS
        outcome->action = KERNEL_DNS_SEND;
        outcome->server = decision->verdict == KERNEL_DNS_REWRITE ? decision->server : *server;
        outcome->via = decision->via;
        // A query that came over TCP goes on over TCP: its answer may be larger than UDP carries.
        outcome->transport = transport == KERNEL_EGRESS_STREAM ? (uint8_t)KERNEL_EGRESS_STREAM : decision->transport;
        return;
    }
}
