// Run under Shadow. Only the virtual accelerator accepts the VMIA command protocol.
#include "core/gpu/gpu.h"
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "GPU guest failed at %d: %s\n", __LINE__, #expr); return 1; } } while (0)

int main(void) {
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelVMIA"));
    CHECK(service);
    io_connect_t device = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &device);
    IOObjectRelease(service);
    if (kr) {
        fprintf(stderr, "IOAccelVMIA open failed: 0x%x\n", kr);
        return 1;
    }
    VmiaGpuCaps caps = {0};
    size_t size = sizeof(caps);
    CHECK(!IOConnectCallStructMethod(device, VMIA_GPU_OP_GET_CAPS, NULL, 0, &caps, &size));
    CHECK(size == sizeof(caps) && caps.protocol_version == VMIA_GPU_PROTOCOL_VERSION);
    CHECK(caps.max_threads_per_threadgroup && caps.max_texture_dimension_2d);
    size_t page = (size_t)getpagesize();
    uint64_t request[] = {page, 0, 0}, buffer[2] = {0};
    uint32_t count = 2;
    CHECK(!IOConnectCallScalarMethod(device, VMIA_GPU_OP_CREATE_BUFFER, request, 3, buffer, &count));
    CHECK(count == 2 && buffer[0] && buffer[1]);
    unsigned char *bytes = (unsigned char *)(uintptr_t)buffer[1];
    memset(bytes, 0x7b, page);
    VmiaGpuCmdBlitFillBuf fill = {
        .hdr = {.op = VMIA_GPU_CMD_BLIT_FILL_BUF, .size = sizeof(fill)},
        .buffer = (uint32_t)buffer[0], .value = 0x86, .offset = 128, .length = 512,
    };
    uint64_t commands[] = {(uintptr_t)&fill, sizeof(fill)}, fence = 0;
    count = 1;
    CHECK(!IOConnectCallScalarMethod(device, VMIA_GPU_OP_SUBMIT, commands, 2, &fence, &count));
    CHECK(count == 1 && fence);
    CHECK(!IOConnectCallScalarMethod(device, VMIA_GPU_OP_WAIT_FENCE, &fence, 1, NULL, NULL));
    for (size_t i = 0; i < page; ++i)
        CHECK(bytes[i] == (i >= 128 && i < 640 ? 0x86 : 0x7b));
    CHECK(!IOConnectCallScalarMethod(device, VMIA_GPU_OP_DESTROY_OBJECT, buffer, 1, NULL, NULL));

    // VMIAMetal asks IOKit for a 64 KiB output buffer even for a short name.
    char source[] = "kernel void vmia_probe(device unsigned int *p [[buffer(0)]]) { p[0] = 1; }";
    uint64_t create[] = {(uintptr_t)source, sizeof(source) - 1, 1}, library = 0;
    count = 1;
    kr = IOConnectCallScalarMethod(device, VMIA_GPU_OP_CREATE_LIBRARY, create, 3, &library, &count);
    if (kr) fprintf(stderr, "create library: 0x%x\n", kr);
    CHECK(!kr);
    CHECK(count == 1 && library);
    char names[65536];
    size = sizeof(names);
    memset(names, 0x5a, size);
    CHECK(!IOConnectCallMethod(device, VMIA_GPU_OP_GET_LIBRARY_FUNCTIONS, &library, 1,
                               NULL, 0, NULL, NULL, names, &size));
    CHECK(size == sizeof("vmia_probe") && !memcmp(names, "vmia_probe", size));
    CHECK(names[size] == 0x5a && names[sizeof(names) - 1] == 0x5a);
    CHECK(!IOConnectCallScalarMethod(device, VMIA_GPU_OP_DESTROY_OBJECT, &library, 1, NULL, NULL));
    CHECK(!IOServiceClose(device));
    puts("Darwin GPU guest: virtual accelerator, shared Metal readback and library names passed");
    return 0;
}
