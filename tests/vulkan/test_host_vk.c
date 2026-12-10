// ASan unit tests for host/vulkan/host_vk.c: capset chaining, buffer write/copy/read,
// compute shader + pipeline + dispatch with bindings & push constants, and reply blob.

#include "../core/check.h"
#include "core/linux_errno.h"
#include "host/vulkan/host_vk.h"
#include "host/vulkan/vk_proto.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    unsigned char bufs[8][256];
    uint32_t shader_words;
    char pipe_entry[64];
    int dispatch_count;
    uint32_t last_gx, last_gy, last_gz, last_nbind, last_push_val;
    int wait_count;
} MockVk;

static void mock_info(void *ctx, VkWireDeviceInfo *out) {
    (void)ctx;
    out->api_version = (1u << 22) | (1u << 12);
    out->vendor_id = 0x1af4;
    out->device_id = 0x1050;
    out->device_type = 3;
    out->memory_heap_size = 256ull << 20;
    strcpy(out->device_name, "Mock Vulkan GPU");
}

static int mock_create_buf(void *ctx, uint32_t id, uint64_t size, uint32_t usage) {
    (void)ctx; (void)usage;
    return (id < 8 && size <= 256) ? 0 : -LINUX_EINVAL;
}

static int mock_write_buf(void *ctx, uint32_t id, uint64_t off, const void *data, uint32_t len) {
    MockVk *m = ctx;
    if (id >= 8 || off + len > 256) return -LINUX_EINVAL;
    memcpy(m->bufs[id] + off, data, len);
    return 0;
}

static int mock_read_buf(void *ctx, uint32_t id, uint64_t off, void *out, uint32_t len) {
    MockVk *m = ctx;
    if (id >= 8 || off + len > 256) return -LINUX_EINVAL;
    memcpy(out, m->bufs[id] + off, len);
    return 0;
}

static int mock_copy_buf(void *ctx, uint32_t src, uint32_t dst, uint64_t soff, uint64_t doff, uint64_t sz) {
    MockVk *m = ctx;
    if (src >= 8 || dst >= 8 || soff + sz > 256 || doff + sz > 256) return -LINUX_EINVAL;
    memcpy(m->bufs[dst] + doff, m->bufs[src] + soff, (size_t)sz);
    return 0;
}

static int mock_create_shader(void *ctx, uint32_t id, const uint32_t *spirv, uint32_t bytes) {
    (void)id; (void)spirv;
    MockVk *m = ctx;
    m->shader_words = bytes / 4;
    return 0;
}

static int mock_create_pipe(void *ctx, uint32_t pid, uint32_t sid, const char *entry) {
    (void)pid; (void)sid;
    MockVk *m = ctx;
    strncpy(m->pipe_entry, entry, sizeof(m->pipe_entry) - 1);
    return 0;
}

static int mock_dispatch(void *ctx, uint32_t pid, uint32_t gx, uint32_t gy, uint32_t gz,
                         const VkWireBinding *b, uint32_t nbind, const void *push, uint32_t push_len) {
    (void)pid;
    MockVk *m = ctx;
    m->dispatch_count++;
    m->last_gx = gx; m->last_gy = gy; m->last_gz = gz; m->last_nbind = nbind;
    if (push && push_len >= 4) memcpy(&m->last_push_val, push, 4);
    // Simulate a vector-add compute kernel: dst[i] = src[i] + push_val
    if (nbind >= 2 && b[0].buf_id < 8 && b[1].buf_id < 8) {
        uint32_t *src = (uint32_t *)(m->bufs[b[0].buf_id] + b[0].offset);
        uint32_t *dst = (uint32_t *)(m->bufs[b[1].buf_id] + b[1].offset);
        for (uint32_t i = 0; i < gx; ++i) dst[i] = src[i] + m->last_push_val;
    }
    return 0;
}

static int32_t mock_wait_idle(void *ctx) {
    MockVk *m = ctx;
    m->wait_count++;
    return 0;
}

static size_t append_cmd(unsigned char *buf, size_t off, uint32_t op, const void *payload, uint32_t plen) {
    uint32_t total = VK_CMD_HEADER_BYTES + plen;
    uint32_t aligned = (total + 3u) & ~3u;
    memcpy(buf + off, &op, 4);
    memcpy(buf + off + 4, &total, 4);
    if (plen) memcpy(buf + off + 8, payload, plen);
    if (aligned > total) memset(buf + off + total, 0, aligned - total);
    return off + aligned;
}

int main(void) {
    MockVk mock;
    memset(&mock, 0, sizeof(mock));
    HostVkApi api = {
        .ctx = &mock,
        .get_device_info = mock_info,
        .create_buffer = mock_create_buf,
        .write_buffer = mock_write_buf,
        .read_buffer = mock_read_buf,
        .copy_buffer = mock_copy_buf,
        .create_shader = mock_create_shader,
        .create_compute_pipeline = mock_create_pipe,
        .dispatch = mock_dispatch,
        .wait_idle = mock_wait_idle,
    };
    HostVk *vk = host_vk_new(&api, NULL);
    CHECK(vk != NULL);
    const HostGpu *gpu = host_vk_gpu(vk);

    uint32_t cid = 0, cver = 0, csz = 0;
    CHECK_EQ(gpu->capset_info(gpu->ctx, 0, &cid, &cver, &csz), 0);
    CHECK_EQ(cid, (uint32_t)HOST_GPU_CAPSET_VULKAN);
    CHECK_EQ(gpu->capset_info(gpu->ctx, 1, &cid, &cver, &csz), -LINUX_EINVAL);

    unsigned char reply[4096];
    memset(reply, 0, sizeof(reply));
    HostGpuResource rinfo = {0};
    CHECK_EQ(gpu->resource_create(gpu->ctx, 7, &rinfo, reply, sizeof(reply)), 0);
    CHECK_EQ(gpu->context_create(gpu->ctx, 1, HOST_GPU_CAPSET_VULKAN, "vk-test"), 0);

    unsigned char cmds[2048];
    size_t len = 0;
    uint32_t res_id = 7;
    len = append_cmd(cmds, len, VK_OP_SET_REPLY_BLOB, &res_id, 4);
    len = append_cmd(cmds, len, VK_OP_GET_DEVICE_INFO, NULL, 0);
    CHECK_EQ(gpu->submit(gpu->ctx, 1, cmds, (uint32_t)len, 1), 0);
    CHECK_EQ(gpu->retired(gpu->ctx), 1u);

    VkWireDeviceInfo info;
    memcpy(&info, reply, sizeof(info));
    CHECK(strcmp(info.device_name, "Mock Vulkan GPU") == 0);

    // Create 2 buffers, upload [10, 20, 30, 40], create shader+pipeline, dispatch +5, readback!
    len = 0;
    struct { uint32_t id, usage; uint64_t size; } cb1 = {1, 0x80, 16}, cb2 = {2, 0x80, 16};
    len = append_cmd(cmds, len, VK_OP_CREATE_BUFFER, &cb1, sizeof(cb1));
    len = append_cmd(cmds, len, VK_OP_CREATE_BUFFER, &cb2, sizeof(cb2));

    unsigned char wbuf[32];
    uint32_t w_id = 1, w_len = 16; uint64_t w_off = 0;
    uint32_t input_vals[4] = {10, 20, 30, 40};
    memcpy(wbuf + 0, &w_id, 4); memcpy(wbuf + 4, &w_len, 4); memcpy(wbuf + 8, &w_off, 8);
    memcpy(wbuf + 16, input_vals, 16);
    len = append_cmd(cmds, len, VK_OP_WRITE_BUFFER, wbuf, 32);

    uint32_t sh_cmd[4] = {10, 8, 0x07230203u, 0x00010100u}; // SPIR-V magic + version 1.1
    len = append_cmd(cmds, len, VK_OP_CREATE_SHADER, sh_cmd, sizeof(sh_cmd));

    unsigned char pipe_cmd[20];
    uint32_t pid = 20, sid = 10, elen = 4;
    memcpy(pipe_cmd + 0, &pid, 4); memcpy(pipe_cmd + 4, &sid, 4); memcpy(pipe_cmd + 8, &elen, 4);
    memcpy(pipe_cmd + 12, "main", 4);
    len = append_cmd(cmds, len, VK_OP_CREATE_COMPUTE_PIPELINE, pipe_cmd, 16);

    unsigned char disp[24 + 2 * sizeof(VkWireBinding) + 4];
    uint32_t dhdr[6] = {20, 4, 1, 1, 2, 4};
    VkWireBinding binds[2] = {{0, 1, 0, 16}, {1, 2, 0, 16}};
    uint32_t push_val = 5;
    memcpy(disp, dhdr, 24);
    memcpy(disp + 24, binds, sizeof(binds));
    memcpy(disp + 24 + sizeof(binds), &push_val, 4);
    len = append_cmd(cmds, len, VK_OP_DISPATCH, disp, (uint32_t)sizeof(disp));
    len = append_cmd(cmds, len, VK_OP_WAIT_IDLE, NULL, 0);

    struct { uint32_t id, len; uint64_t off; } rb = {2, 16, 0};
    len = append_cmd(cmds, len, VK_OP_READ_BUFFER, &rb, sizeof(rb));

    CHECK_EQ(gpu->submit(gpu->ctx, 1, cmds, (uint32_t)len, 2), 0);
    CHECK_EQ(gpu->retired(gpu->ctx), 2u);
    CHECK_EQ(mock.shader_words, 2u);
    CHECK(strcmp(mock.pipe_entry, "main") == 0);
    CHECK_EQ(mock.dispatch_count, 1);
    CHECK_EQ(mock.wait_count, 1);

    uint32_t got_len = 0, out_vals[4] = {0};
    memcpy(&got_len, reply, 4);
    memcpy(out_vals, reply + 4, 16);
    CHECK_EQ(got_len, 16u);
    CHECK_EQ(out_vals[0], 15u);
    CHECK_EQ(out_vals[1], 25u);
    CHECK_EQ(out_vals[2], 35u);
    CHECK_EQ(out_vals[3], 45u);

    gpu->context_destroy(gpu->ctx, 1);
    gpu->resource_destroy(gpu->ctx, 7);
    host_vk_free(vk);
    return check_result();
}
