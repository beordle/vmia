#ifndef VMIA_SIM_SCREEN_H
#define VMIA_SIM_SCREEN_H

#include "../../abi/darwin/iokit.h"
#include <stdlib.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>

// IOKit C entrypoints (linked from IOKit.framework; iOS Simulator headers omit IOKitLib.h).
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
extern kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
extern kern_return_t IOObjectRelease(io_object_t object);
extern kern_return_t IOConnectCallMethod(mach_port_t connection, uint32_t selector,
                                         const uint64_t *input, uint32_t inputCnt,
                                         const void *inputStruct, size_t inputStructCnt,
                                         uint64_t *output, uint32_t *outputCnt,
                                         void *outputStruct, size_t *outputStructCnt);
extern kern_return_t IOServiceClose(io_connect_t connect);

// The viewer can select a different mode before the Simulator opens its display.
static inline io_connect_t vmia_sim_open_display(uint32_t *width, uint32_t *height) {
    *width = DARWIN_FRAMEBUFFER_WIDTH;
    *height = DARWIN_FRAMEBUFFER_HEIGHT;
    CFMutableDictionaryRef match = IOServiceMatching("IOMobileFramebuffer");
    io_service_t svc = match ? IOServiceGetMatchingService(MACH_PORT_NULL, match) : MACH_PORT_NULL;
    if (!svc) {
        match = IOServiceMatching("VMIAFramebuffer");
        if (match) svc = IOServiceGetMatchingService(MACH_PORT_NULL, match);
    }
    if (!svc) return MACH_PORT_NULL;
    io_connect_t conn = MACH_PORT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) return MACH_PORT_NULL;
    uint64_t dims[2] = {0};
    uint32_t count = 2;
    if (IOConnectCallMethod(conn, DARWIN_FRAMEBUFFER_GET_DISPLAY_SIZE, NULL, 0, NULL, 0,
                            dims, &count, NULL, NULL) == KERN_SUCCESS && count == 2 &&
        dims[0] >= 320 && dims[1] >= 240 &&
        dims[0] <= DARWIN_SURFACE_MAX_DIMENSION && dims[1] <= DARWIN_SURFACE_MAX_DIMENSION) {
        *width = (uint32_t)dims[0];
        *height = (uint32_t)dims[1];
    }
    return conn;
}

typedef struct {
    uint32_t x, y, width, height;
} VMIASimViewport;

static inline VMIASimViewport vmia_sim_viewport(uint32_t w, uint32_t h, uint32_t target_w, uint32_t target_h) {
    if (!w || !h || !target_w || !target_h) return (VMIASimViewport){0};
    uint32_t width = target_w, height = target_h;
    if ((uint64_t)w * target_h < (uint64_t)h * target_w)
        width = (uint32_t)((uint64_t)w * target_h / h);
    else
        height = (uint32_t)((uint64_t)h * target_w / w);
    return (VMIASimViewport){(target_w - width) / 2u, (target_h - height) / 2u, width, height};
}

static inline int vmia_sim_axis(uint16_t raw, uint32_t size, uint32_t offset, uint32_t extent, double *value) {
    // Host coordinates are truncated to 15 bits. Include the first pixel on the fitted edge.
    uint32_t start = offset * DARWIN_HID_POINTER_AXIS_MAX / size;
    uint32_t end = (offset + extent) * DARWIN_HID_POINTER_AXIS_MAX / size;
    *value = raw <= start ? 0.0 : raw >= end ? 1.0 : (double)(raw - start) / (end - start);
    return raw >= start && (raw < end || (raw == end && offset + extent == size));
}

static inline void vmia_screen_dims(uint32_t *out_w, uint32_t *out_h, uint32_t *out_ppi) {
    uint32_t w = 1179, h = 2556, ppi = 460;
    const char *ew = getenv("SIMULATOR_MAINSCREEN_WIDTH");
    const char *eh = getenv("SIMULATOR_MAINSCREEN_HEIGHT");
    const char *ep = getenv("SIMULATOR_MAINSCREEN_PITCH");
    if (ew && atoi(ew) >= 320 && atoi(ew) <= 8192) w = (uint32_t)atoi(ew);
    if (eh && atoi(eh) >= 320 && atoi(eh) <= 8192) h = (uint32_t)atoi(eh);
    if (ep && atoi(ep) >= 72 && atoi(ep) <= 1000) ppi = (uint32_t)atoi(ep);
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    if (out_ppi) *out_ppi = ppi;
}

#endif
