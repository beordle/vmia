#ifndef VMIA_SURFACE_WIRE_H
#define VMIA_SURFACE_WIRE_H

#include <mach/mach.h>
#include <stdint.h>

enum {
    VMIA_SURFACE_PORT_SLOT = 2,
    VMIA_SURFACE_MESSAGE = 0x564d01,
    VMIA_VTEST_PRESENT = 63,
};

typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t surface;
    uint32_t token_high, token_low;
    uint32_t opaque;
} VmiaSurfaceMessage;

#endif
