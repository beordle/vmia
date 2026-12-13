// Declaration stubs of <servers/bootstrap.h> (README.md): what the runtime uses, with the macOS
// SDK's prototypes. bootstrap_port itself is declared by <mach/mach_init.h>, which zig ships.
#ifndef VMIA_STUB_SERVERS_BOOTSTRAP_H
#define VMIA_STUB_SERVERS_BOOTSTRAP_H

#include <mach/mach.h>

typedef char name_t[128];

kern_return_t bootstrap_look_up(mach_port_t bp, const name_t service_name, mach_port_t *sp);

#endif
