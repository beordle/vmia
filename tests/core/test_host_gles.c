// Unit tests for host/gles/host_gles.c: command decoding, guest->host name mapping, reply blob.

#include "check.h"
#include "core/linux_errno.h"
#include "host/gles/gles_proto.h"
#include "host/gles/host_gles.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    int contexts, current_ctx;
    uint32_t next_id;
    uint32_t last_rb_bind, last_fb_bind, last_prog_used, last_buf_bind;
    int draw_count;
    float clear_r, clear_g, clear_b, clear_a;
} MockGl;

static uintptr_t mock_ctx_create(void *ctx, int major, int minor, int shared) {
    (void)major, (void)minor, (void)shared;
    MockGl *m = ctx;
    return (uintptr_t)(++m->contexts);
}
static void mock_ctx_destroy(void *ctx, uintptr_t h) {
    (void)h;
    ((MockGl *)ctx)->contexts--;
}
static int mock_make_current(void *ctx, uintptr_t h) {
    ((MockGl *)ctx)->current_ctx = (int)h;
    return 0;
}
static const char *mock_get_string(void *ctx, uint32_t name) {
    (void)ctx;
    return name == 0x1f01 ? "vmia-mock-gpu" : "OpenGL ES 3.0";
}
static uint32_t mock_get_error(void *ctx) { (void)ctx; return 0; }
static void mock_clear_color(void *ctx, float r, float g, float b, float a) {
    MockGl *m = ctx;
    m->clear_r = r, m->clear_g = g, m->clear_b = b, m->clear_a = a;
}
static void mock_gen(void *ctx, int32_t n, uint32_t *ids) {
    MockGl *m = ctx;
    for (int32_t i = 0; i < n; ++i) ids[i] = 100 + (++m->next_id);
}
static void mock_bind_rb(void *ctx, uint32_t t, uint32_t id) { (void)t; ((MockGl *)ctx)->last_rb_bind = id; }
static void mock_bind_fb(void *ctx, uint32_t t, uint32_t id) { (void)t; ((MockGl *)ctx)->last_fb_bind = id; }
static void mock_bind_buf(void *ctx, uint32_t t, uint32_t id) { (void)t; ((MockGl *)ctx)->last_buf_bind = id; }
static uint32_t mock_check_fb(void *ctx, uint32_t t) { (void)ctx, (void)t; return 0x8cd5; }
static uint32_t mock_create_program(void *ctx) { MockGl *m = ctx; return 200 + (++m->next_id); }
static void mock_use_program(void *ctx, uint32_t id) { ((MockGl *)ctx)->last_prog_used = id; }
static void mock_draw_arrays(void *ctx, uint32_t mode, int32_t first, int32_t count) {
    (void)mode, (void)first, (void)count;
    ((MockGl *)ctx)->draw_count++;
}
static void mock_read_pixels(void *ctx, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t fmt, uint32_t type, void *out) {
    (void)ctx, (void)x, (void)y, (void)fmt, (void)type;
    unsigned char *p = out;
    for (int i = 0; i < w * h; ++i) {
        p[i * 4 + 0] = 255;
        p[i * 4 + 1] = 0;
        p[i * 4 + 2] = 0;
        p[i * 4 + 3] = 255;
    }
}

typedef struct {
    unsigned char buf[4096];
    size_t len;
} CmdBuf;

static void push_cmd(CmdBuf *cb, uint32_t op, const void *payload, size_t plen) {
    size_t aligned = (plen + 3u) & ~(size_t)3u;
    uint32_t total = (uint32_t)(GLES_CMD_HEADER_BYTES + aligned);
    memcpy(cb->buf + cb->len, &op, 4);
    memcpy(cb->buf + cb->len + 4, &total, 4);
    if (plen) memcpy(cb->buf + cb->len + 8, payload, plen);
    if (aligned > plen) memset(cb->buf + cb->len + 8 + plen, 0, aligned - plen);
    cb->len += total;
}

// A backend whose submissions take time.
typedef struct { uint64_t given, done; } SlowGpu;
static int slow_context(void *ctx, uint32_t context, uint32_t capset, const char *name) {
    (void)ctx, (void)context, (void)capset, (void)name;
    return 0;
}
static void slow_context_destroy(void *ctx, uint32_t context) { (void)ctx, (void)context; }
static int slow_submit(void *ctx, uint32_t context, const void *commands, uint32_t size, uint64_t fence) {
    (void)context, (void)commands, (void)size;
    ((SlowGpu *)ctx)->given = fence;
    return 0;
}
static uint64_t slow_retired(void *ctx) { return ((SlowGpu *)ctx)->done; }
static int own_pending(void *ctx) { return *(const int *)ctx; }

// The device's one row of fences, over contexts of two backends: done up to one is done in both.
static void test_fences_of_two_backends(void) {
    int pending = 0;
    HostGlesApi api = {.ctx = &pending, .async_pending = own_pending};
    SlowGpu slow = {0};
    HostGpu other = {.ctx = &slow, .context_create = slow_context, .context_destroy = slow_context_destroy,
                     .submit = slow_submit, .retired = slow_retired};
    HostGles *gles = host_gles_new(&api, &other);
    CHECK(gles != NULL);
    const HostGpu *gpu = host_gles_gpu(gles);
    CHECK_EQ(gpu->context_create(gpu->ctx, 1, HOST_GPU_CAPSET_GLES, "own"), 0);
    CHECK_EQ(gpu->context_create(gpu->ctx, 2, 1, "other"), 0);
    CHECK_EQ(gpu->retired(gpu->ctx), 0u);
    CHECK_EQ(gpu->submit(gpu->ctx, 2, NULL, 0, 1), 0);
    CHECK_EQ(gpu->submit(gpu->ctx, 1, NULL, 0, 2), 0);
    CHECK_EQ(gpu->submit(gpu->ctx, 2, NULL, 0, 3), 0);
    CHECK_EQ(gpu->retired(gpu->ctx), 0u); // 2 is done, 1 before it is not
    slow.done = 1;
    CHECK_EQ(gpu->retired(gpu->ctx), 1u);
    slow.done = 3;
    CHECK_EQ(gpu->retired(gpu->ctx), 3u);
    CHECK_EQ(gpu->submit(gpu->ctx, 1, NULL, 0, 4), 0);
    CHECK_EQ(gpu->submit(gpu->ctx, 2, NULL, 0, 5), 0);
    slow.done = 5, pending = 1;
    CHECK_EQ(gpu->retired(gpu->ctx), 3u); // 4 is this one's, and not done
    pending = 0;
    CHECK_EQ(gpu->retired(gpu->ctx), 5u);
    CHECK_EQ(gpu->submit(gpu->ctx, 1, NULL, 0, 6), 0);
    pending = 1;
    CHECK_EQ(gpu->retired(gpu->ctx), 5u);
    host_gles_free(gles);
}

int main(void) {
    test_fences_of_two_backends();
    MockGl mock = {0};
    HostGlesApi api = {
        .ctx = &mock,
        .context_create = mock_ctx_create,
        .context_destroy = mock_ctx_destroy,
        .make_current = mock_make_current,
        .get_string = mock_get_string,
        .get_error = mock_get_error,
        .clear_color = mock_clear_color,
        .gen_renderbuffers = mock_gen,
        .bind_renderbuffer = mock_bind_rb,
        .gen_framebuffers = mock_gen,
        .bind_framebuffer = mock_bind_fb,
        .check_framebuffer_status = mock_check_fb,
        .create_program = mock_create_program,
        .use_program = mock_use_program,
        .gen_buffers = mock_gen,
        .bind_buffer = mock_bind_buf,
        .draw_arrays = mock_draw_arrays,
        .read_pixels = mock_read_pixels,
    };

    HostGles *gles = host_gles_new(&api, NULL);
    CHECK(gles != NULL);
    const HostGpu *gpu = host_gles_gpu(gles);

    uint32_t id = 0, ver = 0, sz = 0;
    CHECK_EQ(gpu->capset_info(gpu->ctx, 0, &id, &ver, &sz), 0);
    CHECK_EQ(id, HOST_GPU_CAPSET_GLES);
    CHECK_EQ(gpu->capset_info(gpu->ctx, 1, &id, &ver, &sz), -LINUX_EINVAL);

    // A backend that cannot save its state (this one, WebGL2): an instance with no GLES context is
    // saved and restored; one with a live context is refused (below).
    uint8_t *saved = NULL;
    size_t saved_size = 0;
    CHECK_EQ(host_gles_snapshot_save(gles, &saved, &saved_size), 0);
    CHECK_EQ(host_gles_snapshot_restore(gles, saved, saved_size), 0);
    CHECK_EQ(host_gles_snapshot_restore(gles, saved, saved_size - 1), -LINUX_EINVAL);
    free(saved);

    CHECK_EQ(gpu->context_create(gpu->ctx, 1, HOST_GPU_CAPSET_GLES, "test"), 0);
    CHECK_EQ(host_gles_snapshot_save(gles, &saved, &saved_size), -LINUX_ENOTSUP);
    CHECK_EQ(mock.contexts, 1);

    unsigned char reply_blob[4096] = {0};
    HostGpuResource rinfo = {.width = sizeof(reply_blob), .height = 1, .depth = 1, .array_size = 1};
    CHECK_EQ(gpu->resource_create(gpu->ctx, 7, &rinfo, reply_blob, sizeof(reply_blob)), 0);

    CmdBuf cb = {0};
    uint32_t res_id = 7;
    push_cmd(&cb, GLES_OP_SET_REPLY_BLOB, &res_id, 4);

    uint32_t gen_rb[2] = {1, 5}; // count=1, guest_id=5
    push_cmd(&cb, GLES_OP_GEN_RENDERBUFFERS, gen_rb, sizeof(gen_rb));
    uint32_t bind_rb[2] = {0x8d41, 5};
    push_cmd(&cb, GLES_OP_BIND_RENDERBUFFER, bind_rb, sizeof(bind_rb));

    uint32_t prog_gid = 9;
    push_cmd(&cb, GLES_OP_CREATE_PROGRAM, &prog_gid, 4);
    push_cmd(&cb, GLES_OP_USE_PROGRAM, &prog_gid, 4);

    float cc[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    push_cmd(&cb, GLES_OP_CLEAR_COLOR, cc, sizeof(cc));

    uint32_t draw[3] = {4, 0, 3};
    push_cmd(&cb, GLES_OP_DRAW_ARRAYS, draw, sizeof(draw));

    uint32_t str_name = 0x1f01;
    push_cmd(&cb, GLES_OP_GET_STRING, &str_name, 4);

    CHECK_EQ(gpu->submit(gpu->ctx, 1, cb.buf, (uint32_t)cb.len, 1), 0);
    CHECK_EQ(gpu->retired(gpu->ctx), 1u);
    CHECK_EQ(mock.last_rb_bind, 101u);   // guest 5 -> host 101
    CHECK_EQ(mock.last_prog_used, 202u); // guest 9 -> host 202
    CHECK_EQ(mock.draw_count, 1);
    CHECK(mock.clear_b == 1.0f);
    uint32_t slen = 0;
    memcpy(&slen, reply_blob, 4);
    CHECK(!strcmp((const char *)(reply_blob + 4), "vmia-mock-gpu"));

    // ReadPixels into reply blob.
    cb.len = 0;
    int32_t rp[7] = {0, 0, 2, 2, 0x1908, 0x1401, 16};
    push_cmd(&cb, GLES_OP_READ_PIXELS, rp, sizeof(rp));
    CHECK_EQ(gpu->submit(gpu->ctx, 1, cb.buf, (uint32_t)cb.len, 2), 0);
    CHECK_EQ(reply_blob[4], 255u);
    CHECK_EQ(reply_blob[5], 0u);
    CHECK_EQ(reply_blob[6], 0u);
    CHECK_EQ(reply_blob[7], 255u);

    host_gles_free(gles);
    CHECK_EQ(mock.contexts, 0);
    return check_result();
}
