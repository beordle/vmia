// The egress handler's decisions on the trace (--trace=net): the audit sink every host gets
// from kernel_egress_attach when the trace asks for the network and no other sink is set. One line
// per decision, on standard error, as core/trace.c writes the system calls:
//
//   [trace:egress] dns A example.com @10.0.2.3:53 fake-ip -> 198.18.0.5
//   [trace:egress] dns A example.com @10.0.2.3:53/udp remote -> cache     (the answer cache's)
//   [trace:egress] tcp 198.18.0.5:443 (example.com) proxy -> example.com:443

#include "egress.h"
#include "dialer.h"
#include "../guest.h"

#include <stdio.h>

static void trace_record(void *context, const KernelEgressAuditEvent *event) {
    (void)context;
    char destination[300], mapped[300] = "";
    kernel_net_format(event->destination, destination, sizeof(destination));
    if (event->mapped) kernel_net_format(event->mapped, mapped, sizeof(mapped));
    const char *transport = event->transport == KERNEL_EGRESS_STREAM ? "tcp" : "udp";
    if (event->kind == KERNEL_EGRESS_AUDIT_ROUTE) {
        fprintf(stderr, "[trace:egress] %s %s%s%s%s %s -> %s\n", transport, destination, event->name ? " (" : "",
                event->name ? event->name : "", event->name ? ")" : "", event->decision, mapped);
        return;
    }
    char answers[256] = "";
    size_t used = 0;
    for (size_t i = 0; i < event->address_count && used + 48 < sizeof(answers); ++i) {
        KernelNetEndpoint address = kernel_net_endpoint_at(&event->addresses[i], 0);
        char text[64];
        size_t length = kernel_net_format(&address, text, sizeof(text));
        if (length >= 2) text[length - 2] = 0; // the address without its ":0"
        used += (size_t)snprintf(answers + used, sizeof(answers) - used, "%s%s", i ? "," : "", text);
    }
    const char *type = event->type == 1 ? "A" : event->type == 28 ? "AAAA" : NULL;
    char number[16];
    if (!type) snprintf(number, sizeof(number), "type%u", event->type);
    fprintf(stderr, "[trace:egress] dns %s %s @%s/%s %s -> %s\n", type ? type : number, event->name ? event->name : "",
            destination, transport, event->decision[0] ? event->decision : "(no rule)",
            event->cached ? "cache" : mapped[0] ? mapped : answers[0] ? answers : event->address_count ? "" : "-");
}

void kernel_egress_trace_dial(const KernelDialEnd *end, int published) {
    if (!(linux_trace_mask() & TRACE_CAT_NET)) return;
    fprintf(stderr, "[trace:egress] dial %s description %u.%u serial %u: %s%s\n",
            end->command == KERNEL_SOCKS5_UDP_ASSOCIATE ? "associate" : "connect", end->description.index,
            end->description.generation, end->serial, end->error ? "failed " : "made",
            published ? "" : " (the attempt is over)");
    if (end->error) fprintf(stderr, "[trace:egress]   errno %d\n", -end->error);
}

KernelEgressAudit kernel_egress_trace_audit(void) {
    if (!(linux_trace_mask() & TRACE_CAT_NET)) return (KernelEgressAudit){0};
    return (KernelEgressAudit){.record = trace_record};
}
