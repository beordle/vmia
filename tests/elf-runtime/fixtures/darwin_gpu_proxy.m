// One supervisor connection and one shared page. The test stands in for the
// job broker, leaving the proxy, command translation, service and Metal intact.
#include "host/darwin/gpu_ipc.h"
#include "host/darwin/instance_shared.h"

#import <Metal/Metal.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "GPU proxy failed at %d: %s\n", __LINE__, #expr); return 1; } } while (0)

static int endpoint = -1;

int darwin_instance_gpu_connect(void) {
    int fd = endpoint;
    endpoint = -1;
    return fd;
}

int main(void) {
    alarm(20);
    const KernelGpuBackend *proxy = &darwin_host_gpu_proxy_backend;
    // An attached worker that cannot connect must never create its own device.
    CHECK(!proxy->context_create());
    @autoreleasepool {
        if (!MTLCopyAllDevices().count) {
            puts("Darwin GPU proxy: connection failure passed, Metal readback and guest skipped (no device)");
            return 77;
        }
    }
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    CHECK(!darwin_gpu_server_start(pair[0]));
    int observer = dup(pair[1]);
    CHECK(observer >= 0);
    endpoint = pair[1];
    KernelGpuContext context;
    kernel_gpu_context_init(&context, proxy);
    void *ctx = context.backend_ctx;
    CHECK(ctx && endpoint == -1);
    VmiaGpuCaps caps = {0};
    proxy->get_caps(ctx, &caps);
    CHECK(caps.protocol_version == VMIA_GPU_PROTOCOL_VERSION);
    size_t page = (size_t)getpagesize();
    uint64_t size = 0;
    int fd = -1;
    void *object = NULL;
    CHECK(!proxy->buffer_create_shared(ctx, page, 0, &object, &fd, &size));
    CHECK(object && fd >= 0 && size == page);
    unsigned char *bytes = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    CHECK(bytes != MAP_FAILED);
    memset(bytes, 0x35, page);
    // Use a client handle unrelated to the first handle issued by the server.
    context.capacity = 8;
    context.objects = calloc(context.capacity, sizeof(*context.objects));
    CHECK(context.objects);
    context.objects[7] = (KernelGpuObject){.kind = VMIA_GPU_OBJ_BUFFER, .size = page, .backend_obj = object};
    VmiaGpuCmdBlitFillBuf fill = {
        .hdr = {.op = VMIA_GPU_CMD_BLIT_FILL_BUF, .size = sizeof(fill)},
        .buffer = 7, .value = 0xa6, .offset = 64, .length = 256,
    };
    uint64_t fence = 0;
    CHECK(!proxy->submit(ctx, &context, &fill, sizeof(fill), &fence));
    CHECK(fence && !proxy->wait_fence(ctx, fence));
    for (size_t i = 0; i < page; ++i)
        CHECK(bytes[i] == (i >= 64 && i < 320 ? 0xa6 : 0x35));
    kernel_gpu_context_destroy(&context);
    CHECK(!munmap(bytes, page));
    // The detached service closes its end after releasing the Metal resources.
    CHECK(!shutdown(observer, SHUT_WR));
    char extra;
    CHECK(read(observer, &extra, 1) == 0);
    close(observer);
    puts("Darwin GPU proxy: connection failure, Metal fill, fence and shared readback passed");
    return 0;
}
