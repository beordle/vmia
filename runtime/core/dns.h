#ifndef VMIA_CORE_DNS_H
#define VMIA_CORE_DNS_H

#include <stddef.h>
#include <stdint.h>

#define VMIA_DNS_PROXY_ENV "VMIA_DNS_PROXY"
#define VMIA_DNS_PORT_ENV "VMIA_INTERNAL_DNS_PORT"
#define VMIA_DNS_RESOLV_CONF "nameserver 127.0.0.53\noptions timeout:3 attempts:2\n"

struct sockaddr;
typedef struct VmiaDns VmiaDns;

// A null service means strict DNS was not requested. A numeric proxy URL
// enables strict DNS; setup errors must stop the launch.
int vmia_network_start(VmiaDns **service);
void vmia_dns_stop(VmiaDns *service);
uint16_t vmia_dns_port(void);
int vmia_dns_use_port(const char *text);
void vmia_dns_set_port(uint16_t port);
int vmia_dns_route(struct sockaddr *address, size_t size);
void vmia_dns_peer(struct sockaddr *address, size_t size);

#endif
