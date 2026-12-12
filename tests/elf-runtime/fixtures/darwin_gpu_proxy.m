// One supervisor connection and two shared pages. The test stands in for the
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

// Copy an interior rectangle into a CPU-filled surface. A full texture
// readback must preserve the border, row padding and unused part of the page.
static int check_surface_blits(KernelGpuContext *context, int fd, unsigned char *bytes, size_t page) {
    const KernelGpuBackend *proxy = context->backend;
    void *ctx = context->backend_ctx;
    enum { stride = 256, width = 48, height = 16 };
    CHECK(page >= stride * height);
    VmiaGpuTextureDesc desc = {
        .texture_type = MTLTextureType2D, .pixel_format = MTLPixelFormatBGRA8Unorm,
        .width = width, .height = height, .depth = 1, .bytes_per_row = stride,
        .has_surface = 1, .pixels_size = page,
    };
    for (unsigned i = 0; i < 2; ++i) {
        void *tex = proxy->texture_create_shared(ctx, context, &desc, fd, i * page, 2 * page);
        CHECK(tex);
        context->objects[5 + i] = (KernelGpuObject){.kind = VMIA_GPU_OBJ_TEXTURE, .size = page, .backend_obj = tex};
    }
    const struct {
        unsigned from_buffer, x, y, w, h;
    } cases[] = {
        {0, 9, 4, 17, 7}, {1, 9, 4, 17, 7}, // Interior rectangles.
        {0, 0, 0, width - 1, height}, {1, 0, 0, width, height - 1}, // One untouched edge.
        {0, 0, 0, width, height}, {1, 0, 0, width, height}, // Full overwrites.
    };
    int failed = 0;
    for (unsigned pass = 0; pass < sizeof(cases) / sizeof(cases[0]); ++pass) {
        unsigned x = cases[pass].x, y = cases[pass].y, w = cases[pass].w, h = cases[pass].h;
        unsigned from_buffer = cases[pass].from_buffer;
        VmiaGpuCmdBlitCopyTex texture = {
            .hdr = {.op = VMIA_GPU_CMD_BLIT_COPY_TEX_TO_TEX, .size = sizeof(texture)},
            .src_texture = 5, .dst_texture = 6, .dst_x = x, .dst_y = y, .width = w, .height = h, .depth = 1,
        };
        VmiaGpuCmdBlitBufTex buffer = {
            .hdr = {.op = VMIA_GPU_CMD_BLIT_COPY_BUF_TO_TEX, .size = sizeof(buffer)},
            .buffer = 7, .texture = 6, .bytes_per_row = stride, .bytes_per_image = stride * h,
            .x = x, .y = y, .width = w, .height = h, .depth = 1,
        };
        // Change the backing between submissions to catch stale texture contents.
        unsigned char border = (unsigned char)(0x5c + pass);
        for (size_t i = 0; i < page; ++i) bytes[i] = (unsigned char)(i + i / stride + pass);
        memset(bytes + page, border, page);
        uint64_t fence = 0;
        const void *cmd = from_buffer ? (const void *)&buffer : (const void *)&texture;
        CHECK(!proxy->submit(ctx, context, cmd, from_buffer ? sizeof(buffer) : sizeof(texture), &fence));
        CHECK(fence && !proxy->wait_fence(ctx, fence));
        size_t bad_inside = 0, bad_outside = 0;
        for (size_t i = 0; i < page; ++i) {
            CHECK(bytes[i] == (unsigned char)(i + i / stride + pass));
            size_t row = i / stride, col = i % stride;
            if (row >= y && row < y + h && col >= x * 4 && col < (x + w) * 4)
                bad_inside += bytes[page + i] != bytes[(row - y) * stride + col - x * 4];
            else
                bad_outside += bytes[page + i] != border;
        }
        fprintf(stderr, "Darwin GPU %s to texture %ux%u: %zu incorrect bytes inside, %zu outside\n",
                from_buffer ? "buffer" : "texture", w, h, bad_inside, bad_outside);
        failed |= bad_inside || bad_outside;
    }
    return failed;
}

// The broker may hand off a socket before the Metal device and queue exist.
// A closed peer or an incomplete capability reply must not publish a device.
static int check_startup(const KernelGpuBackend *proxy) {
    enum { CLOSED, ERROR_REPLY, SHORT_REPLY, WRONG_VERSION, ZERO_LIMITS };
    for (int mode = CLOSED; mode <= ZERO_LIMITS; ++mode) {
        int pair[2];
        CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        if (mode != CLOSED) {
            VmiaGpuCaps caps = {.protocol_version = VMIA_GPU_PROTOCOL_VERSION};
            if (mode != ZERO_LIMITS) {
                caps.max_threads_per_threadgroup = 1024;
                caps.max_texture_dimension_2d = 16384;
            }
            if (mode == WRONG_VERSION) ++caps.protocol_version;
            GpuIpcResp reply = {.magic = GPU_IPC_MAGIC, .payload_len = sizeof(caps)};
            if (mode == ERROR_REPLY) reply.status = -1;
            if (mode == SHORT_REPLY) reply.payload_len = sizeof(caps.protocol_version);
            CHECK(write(pair[0], &reply, sizeof(reply)) == sizeof(reply));
            CHECK(write(pair[0], &caps, reply.payload_len) == reply.payload_len);
            CHECK(!shutdown(pair[0], SHUT_WR));
        } else {
            close(pair[0]);
        }
        endpoint = pair[1];
        CHECK(!proxy->context_create());
        CHECK(endpoint == -1);
        if (mode != CLOSED) close(pair[0]);
    }
    return 0;
}

int main(void) {
    alarm(20);
    const KernelGpuBackend *proxy = &darwin_host_gpu_proxy_backend;
    // An attached worker that cannot connect must never create its own device.
    CHECK(!proxy->context_create());
    CHECK(!check_startup(proxy));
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
    CHECK(caps.max_threads_per_threadgroup && caps.max_texture_dimension_2d);
    size_t page = (size_t)getpagesize();
    uint64_t size = 0;
    int fd = -1;
    void *object = NULL;
    CHECK(!proxy->buffer_create_shared(ctx, 2 * page, 0, &object, &fd, &size));
    CHECK(object && fd >= 0 && size == 2 * page);
    unsigned char *bytes = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(bytes != MAP_FAILED);
    memset(bytes, 0x35, size);
    // Use a client handle unrelated to the first handle issued by the server.
    context.capacity = 8;
    context.objects = calloc(context.capacity, sizeof(*context.objects));
    CHECK(context.objects);
    context.objects[7] = (KernelGpuObject){.kind = VMIA_GPU_OBJ_BUFFER, .size = size, .backend_obj = object};
    VmiaGpuCmdBlitFillBuf fill = {
        .hdr = {.op = VMIA_GPU_CMD_BLIT_FILL_BUF, .size = sizeof(fill)},
        .buffer = 7, .value = 0xa6, .offset = 64, .length = 256,
    };
    uint64_t fence = 0;
    CHECK(!proxy->submit(ctx, &context, &fill, sizeof(fill), &fence));
    CHECK(fence && !proxy->wait_fence(ctx, fence));
    for (size_t i = 0; i < size; ++i)
        CHECK(bytes[i] == (i >= 64 && i < 320 ? 0xa6 : 0x35));
    int failed = check_surface_blits(&context, fd, bytes, page);
    close(fd);
    kernel_gpu_context_destroy(&context);
    CHECK(!munmap(bytes, size));
    // The detached service closes its end after releasing the Metal resources.
    CHECK(!shutdown(observer, SHUT_WR));
    char extra;
    CHECK(read(observer, &extra, 1) == 0);
    close(observer);
    CHECK(!failed);
    puts("Darwin GPU proxy: connection failure, Metal fill, fence and shared readback passed");
    return 0;
}
