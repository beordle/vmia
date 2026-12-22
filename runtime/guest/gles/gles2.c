// Bare-syscall libGLESv2.so.2 guest driver (refactor/42-gles.md, section 4.5).
// Serializes GLES 3.0 calls over /dev/dri/renderD128 (HOST_GPU_CAPSET_GLES = 25).

#include "gles_internal.h"
#include "sys_linux.h"
#include "host/gles/gles_proto.h"

#include <stddef.h>
#include <stdint.h>

#define GL_EXPORT __attribute__((visibility("default")))

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef unsigned int GLbitfield;
typedef int GLint;
typedef int GLsizei;
typedef float GLfloat;
typedef unsigned char GLubyte;
typedef unsigned char GLboolean;
typedef char GLchar;
typedef intptr_t GLsizeiptr;
typedef intptr_t GLintptr;

// DRM virtio-gpu ioctl encodings (Linux include/uapi/drm/virtgpu_drm.h).
#define DRM_IOC(dir, nr, sz) (((unsigned long)(dir) << 30) | ((unsigned long)(sz) << 16) | (0x64ul << 8) | (unsigned long)(nr))
#define IOCTL_VIRTGPU_MAP DRM_IOC(3, 0x41, 16)
#define IOCTL_VIRTGPU_EXECBUFFER DRM_IOC(1, 0x42, 48)
#define IOCTL_VIRTGPU_WAIT DRM_IOC(3, 0x48, 8)
#define IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB DRM_IOC(3, 0x4a, 48)
#define IOCTL_VIRTGPU_CONTEXT_INIT DRM_IOC(3, 0x4b, 16)
#define IOCTL_PRIME_HANDLE_TO_FD DRM_IOC(3, 0x2d, 12)
#define IOCTL_GEM_CLOSE DRM_IOC(1, 0x09, 8)

enum {
    CMD_BUF_CAP = 256u << 10,
    REPLY_BLOB_SIZE = 1u << 20,
    MAX_THREADS = 16,
};

struct VmiaGlesCtx {
    int fd;
    int lost;
    int err_clean;
    int unpack_align;
    int unpack_row_len;
    int unpack_skip_px;
    int unpack_skip_rows;
    uint32_t reply_bo;
    uint32_t reply_res;
    unsigned char *reply;
    unsigned char *cmd;
    size_t cmd_len;
    uint32_t next_id;
    uint32_t default_fbo;
    uint32_t bound_fbo;
    char str_vendor[128];
    char str_renderer[256];
    char str_version[128];
    char str_glsl[128];
    char str_ext[2048];
    int has_vendor, has_renderer, has_version, has_glsl, has_ext;
    uint32_t bound_tex_id;
    GLsizei tex_w[256];
    GLsizei tex_h[256];
};

static struct {
    long tid;
    VmiaGlesCtx *ctx;
} thread_slots[MAX_THREADS];

static int active_ctx_count = 0;
static VmiaGlesCtx *single_ctx = NULL;

static VmiaGlesCtx *current_ctx(void) {
    // Fast path: 99% of OpenGL apps bind a single active context at a time — avoid a full
    // SYS_gettid guest->host syscall trap on every single glUniform/glBind/glDraw call!
    if (active_ctx_count == 1) return single_ctx;
    if (active_ctx_count == 0) return NULL;
    long tid = sys_gettid();
    for (int i = 0; i < MAX_THREADS; ++i)
        if (thread_slots[i].tid == tid) return thread_slots[i].ctx;
    return NULL;
}

static void refresh_single_ctx(void) {
    int count = 0;
    VmiaGlesCtx *only = NULL;
    for (int i = 0; i < MAX_THREADS; ++i) {
        if (thread_slots[i].tid && thread_slots[i].ctx) {
            only = thread_slots[i].ctx;
            count++;
        }
    }
    single_ctx = (count == 1) ? only : NULL;
    active_ctx_count = count;
}

static void set_current_ctx(VmiaGlesCtx *ctx) {
    long tid = sys_gettid();
    int empty = -1;
    for (int i = 0; i < MAX_THREADS; ++i) {
        if (thread_slots[i].tid == tid) {
            thread_slots[i].ctx = ctx;
            if (!ctx) thread_slots[i].tid = 0;
            refresh_single_ctx();
            return;
        }
        if (empty < 0 && thread_slots[i].tid == 0) empty = i;
    }
    if (ctx && empty >= 0) {
        thread_slots[empty].tid = tid;
        thread_slots[empty].ctx = ctx;
        refresh_single_ctx();
    }
}

static int submit_cmds(VmiaGlesCtx *c, int wait_reply) {
    if (!c || c->fd < 0 || !c->cmd_len) return 0;
    uint32_t handles[1] = {c->reply_bo};
    struct {
        uint32_t flags, size;
        uint64_t command, bo_handles;
        uint32_t num_bo_handles;
        int32_t fence_fd;
        uint32_t ring_idx, pad;
    } eb;
    gles_memset(&eb, 0, sizeof(eb));
    eb.size = (uint32_t)c->cmd_len;
    eb.command = (uint64_t)(uintptr_t)c->cmd;
    eb.bo_handles = (uint64_t)(uintptr_t)handles;
    eb.num_bo_handles = 1;
    eb.fence_fd = -1;
    long r = sys_ioctl(c->fd, IOCTL_VIRTGPU_EXECBUFFER, &eb);
    c->cmd_len = 0;
    if (r < 0) {
        if (r == -19) c->lost = 1; // -ENODEV: GPU hot-unplugged or retired across migration
        return -1;
    }
    if (wait_reply) {
        struct { uint32_t handle, flags; } w = {c->reply_bo, 0};
        long wr = sys_ioctl(c->fd, IOCTL_VIRTGPU_WAIT, &w);
        if (wr < 0) {
            if (wr == -19) c->lost = 1;
            return -1;
        }
    }
    return 0;
}

GL_EXPORT int vmia_gles_ctx_lost(void) {
    VmiaGlesCtx *c = current_ctx();
    return c ? c->lost : 0;
}

typedef uint32_t __attribute__((aligned(1))) gles_u32_u;
typedef int32_t __attribute__((aligned(1))) gles_i32_u;
typedef float __attribute__((aligned(1))) gles_f32_u;
typedef uint64_t __attribute__((aligned(1))) gles_u64_u;

static unsigned char *begin_cmd(VmiaGlesCtx *c, uint32_t op, size_t payload_bytes) {
    if (op != GLES_OP_GET_ERROR) c->err_clean = 0;
    size_t aligned = (payload_bytes + 3u) & ~(size_t)3u;
    size_t total = GLES_CMD_HEADER_BYTES + aligned;
    if (total > CMD_BUF_CAP) return NULL;
    if (c->cmd_len + total > CMD_BUF_CAP) {
        if (submit_cmds(c, 0) < 0) return NULL;
    }
    unsigned char *dst = c->cmd + c->cmd_len;
    *(gles_u32_u *)dst = op;
    *(gles_u32_u *)(dst + 4) = (uint32_t)total;
    if (aligned > payload_bytes) gles_memset(dst + 8 + payload_bytes, 0, aligned - payload_bytes);
    c->cmd_len += total;
    return dst + 8;
}

static void put_u32(unsigned char *p, size_t off, uint32_t v) { *(gles_u32_u *)(p + off) = v; }
static void put_i32(unsigned char *p, size_t off, int32_t v) { *(gles_i32_u *)(p + off) = v; }
static void put_f32(unsigned char *p, size_t off, float v) { *(gles_f32_u *)(p + off) = v; }
static void put_u64(unsigned char *p, size_t off, uint64_t v) { *(gles_u64_u *)(p + off) = v; }

GL_EXPORT VmiaGlesCtx *vmia_gles_ctx_create(void) {
    int fd = sys_open_rw("/dev/dri/renderD128");
    if (fd < 0) return NULL;

    struct { uint64_t param, value; } param = {1 /* CAPSET_ID */, GLES_CAPSET_ID};
    struct { uint32_t num_params, pad; uint64_t ptr; } ci = {1, 0, (uint64_t)(uintptr_t)&param};
    if (sys_ioctl(fd, IOCTL_VIRTGPU_CONTEXT_INIT, &ci) < 0) {
        sys_close(fd);
        return NULL;
    }

    struct {
        uint32_t blob_mem, blob_flags, bo_handle, res_handle;
        uint64_t size;
        uint32_t pad, cmd_size;
        uint64_t cmd, blob_id;
    } blob;
    gles_memset(&blob, 0, sizeof(blob));
    blob.blob_mem = 1; // VIRTGPU_BLOB_MEM_GUEST
    blob.blob_flags = 1; // MAPPABLE
    blob.size = REPLY_BLOB_SIZE;
    if (sys_ioctl(fd, IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &blob) < 0) {
        sys_close(fd);
        return NULL;
    }

    struct { uint64_t offset; uint32_t handle, pad; } map_req = {0, blob.bo_handle, 0};
    if (sys_ioctl(fd, IOCTL_VIRTGPU_MAP, &map_req) < 0) {
        sys_close(fd);
        return NULL;
    }
    unsigned char *reply = sys_mmap(NULL, REPLY_BLOB_SIZE, GLES_PROT_READ | GLES_PROT_WRITE,
                                    GLES_MAP_SHARED, fd, (int64_t)map_req.offset);
    if (!reply) {
        sys_close(fd);
        return NULL;
    }

    unsigned char *mem = sys_mmap(NULL, sizeof(VmiaGlesCtx) + CMD_BUF_CAP, GLES_PROT_READ | GLES_PROT_WRITE,
                                  GLES_MAP_PRIVATE | GLES_MAP_ANONYMOUS, -1, 0);
    if (!mem) {
        sys_munmap(reply, REPLY_BLOB_SIZE);
        sys_close(fd);
        return NULL;
    }
    VmiaGlesCtx *c = (VmiaGlesCtx *)mem;
    gles_memset(c, 0, sizeof(*c));
    c->fd = fd;
    c->reply_bo = blob.bo_handle;
    c->reply_res = blob.res_handle;
    c->reply = reply;
    c->cmd = mem + sizeof(VmiaGlesCtx);
    c->next_id = 1;
    c->unpack_align = 4;

    unsigned char *p = begin_cmd(c, GLES_OP_SET_REPLY_BLOB, 4);
    if (p) put_u32(p, 0, c->reply_res);
    submit_cmds(c, 0);
    return c;
}

GL_EXPORT void vmia_gles_ctx_flush(VmiaGlesCtx *c) {
    if (c) submit_cmds(c, 0);
}

static void (*viewport_hook)(int32_t w, int32_t h) = NULL;

GL_EXPORT void vmia_gles_set_viewport_hook(void (*fn)(int32_t w, int32_t h)) {
    viewport_hook = fn;
}

GL_EXPORT void vmia_gles_set_default_fbo(uint32_t fbo) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    c->default_fbo = fbo;
    c->bound_fbo = fbo;
    unsigned char *p = begin_cmd(c, GLES_OP_BIND_FRAMEBUFFER, 8);
    if (p) put_u32(p, 0, 0x8D40 /* GL_FRAMEBUFFER */), put_u32(p, 4, fbo);
}

// Exports a renderbuffer as a PRIME dma-buf fd for zero-copy Wayland zwp_linux_dmabuf_v1 presentation.
GL_EXPORT int vmia_gles_export_rb_dmabuf(uint32_t rb_id, int32_t w, int32_t h) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || c->fd < 0 || !rb_id || w <= 0 || h <= 0) return -1;
    struct {
        uint32_t blob_mem, blob_flags, bo_handle, res_handle;
        uint64_t size;
        uint32_t pad, cmd_size;
        uint64_t cmd, blob_id;
    } blob;
    gles_memset(&blob, 0, sizeof(blob));
    blob.blob_mem = 1;
    blob.blob_flags = 2; // SHAREABLE
    blob.size = 4096;
    if (sys_ioctl(c->fd, IOCTL_VIRTGPU_RESOURCE_CREATE_BLOB, &blob) < 0) return -1;
    unsigned char *p = begin_cmd(c, GLES_OP_EXPORT_RENDERBUFFER, 8);
    if (!p) return -1;
    put_u32(p, 0, rb_id);
    put_u32(p, 4, blob.res_handle);
    if (submit_cmds(c, 0) < 0) return -1;
    struct { uint32_t handle, flags; int32_t fd; } prime = {blob.bo_handle, 02000000 /* CLOEXEC */, -1};
    if (sys_ioctl(c->fd, IOCTL_PRIME_HANDLE_TO_FD, &prime) < 0) return -1;
    return prime.fd;
}

GL_EXPORT int vmia_gles_ctx_make_current(VmiaGlesCtx *c) {
    VmiaGlesCtx *prev = current_ctx();
    if (prev && prev != c) submit_cmds(prev, 0);
    set_current_ctx(c);
    return 1;
}

GL_EXPORT void vmia_gles_ctx_destroy(VmiaGlesCtx *c) {
    if (!c) return;
    if (current_ctx() == c) set_current_ctx(NULL);
    submit_cmds(c, 0);
    if (c->reply) sys_munmap(c->reply, REPLY_BLOB_SIZE);
    if (c->fd >= 0) {
        struct { uint32_t handle, pad; } gc = {c->reply_bo, 0};
        sys_ioctl(c->fd, IOCTL_GEM_CLOSE, &gc);
        sys_close(c->fd);
    }
    sys_munmap(c, sizeof(VmiaGlesCtx) + CMD_BUF_CAP);
}

// ---- GLES 3.0 entrypoints -----------------------------------------------------------------------

static void gen_objects(uint32_t op, GLsizei n, GLuint *names) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || n <= 0 || !names) return;
    unsigned char *p = begin_cmd(c, op, 4 + (size_t)n * 4);
    if (!p) return;
    put_u32(p, 0, (uint32_t)n);
    for (GLsizei i = 0; i < n; ++i) {
        GLuint id = c->next_id++;
        names[i] = id;
        put_u32(p, 4 + (size_t)i * 4, id);
    }
}

static void delete_objects(uint32_t op, GLsizei n, const GLuint *names) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || n <= 0 || !names) return;
    unsigned char *p = begin_cmd(c, op, 4 + (size_t)n * 4);
    if (!p) return;
    put_u32(p, 0, (uint32_t)n);
    for (GLsizei i = 0; i < n; ++i) put_u32(p, 4 + (size_t)i * 4, names[i]);
}

GL_EXPORT const GLubyte *glGetString(GLenum name) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return NULL;
    char *dst = NULL;
    size_t cap = 0;
    int *flag = NULL;
    switch (name) {
    case 0x1f00: dst = c->str_vendor, cap = sizeof(c->str_vendor), flag = &c->has_vendor; break;
    case 0x1f01: dst = c->str_renderer, cap = sizeof(c->str_renderer), flag = &c->has_renderer; break;
    case 0x1f02: dst = c->str_version, cap = sizeof(c->str_version), flag = &c->has_version; break;
    case 0x8b8c: dst = c->str_glsl, cap = sizeof(c->str_glsl), flag = &c->has_glsl; break;
    case 0x1f03: dst = c->str_ext, cap = sizeof(c->str_ext), flag = &c->has_ext; break;
    default: return NULL;
    }
    if (*flag) return (const GLubyte *)dst;
    unsigned char *p = begin_cmd(c, GLES_OP_GET_STRING, 4);
    if (!p) return NULL;
    put_u32(p, 0, name);
    if (submit_cmds(c, 1) < 0) return NULL;
    uint32_t len = 0;
    gles_memcpy(&len, c->reply, 4);
    if (len >= cap) len = (uint32_t)cap - 1;
    if (len) gles_memcpy(dst, c->reply + 4, len);
    dst[len] = 0;
    *flag = 1;
    return (const GLubyte *)dst;
}

GL_EXPORT GLenum glGetError(void) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return 0;
    if (c->err_clean && c->cmd_len == 0) return 0;
    if (!begin_cmd(c, GLES_OP_GET_ERROR, 0) || submit_cmds(c, 1) < 0) return 0x0502;
    uint32_t err = *(const gles_u32_u *)c->reply;
    if (err == 0) c->err_clean = 1;
    return err;
}

GL_EXPORT void glGetIntegerv(GLenum pname, GLint *data) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || !data) return;
    unsigned char *p = begin_cmd(c, GLES_OP_GET_INTEGERV, 8);
    if (!p) return;
    put_u32(p, 0, pname);
    put_u32(p, 4, 4);
    if (submit_cmds(c, 1) < 0) return;
    uint32_t bytes = 0;
    gles_memcpy(&bytes, c->reply, 4);
    if (bytes >= 4) gles_memcpy(data, c->reply + 4, 4);
}

GL_EXPORT void glFlush(void) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    begin_cmd(c, GLES_OP_FLUSH, 0);
    submit_cmds(c, 0);
}

GL_EXPORT void glFinish(void) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    begin_cmd(c, GLES_OP_FINISH, 0);
    submit_cmds(c, 1);
}

GL_EXPORT void glViewport(GLint x, GLint y, GLsizei w, GLsizei h) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    if (viewport_hook && x == 0 && y == 0 && w > 1 && h > 1 &&
        (c->bound_fbo == 0 || c->bound_fbo == c->default_fbo)) {
        viewport_hook(w, h);
    }
    unsigned char *p = begin_cmd(c, GLES_OP_VIEWPORT, 16);
    if (p) put_i32(p, 0, x), put_i32(p, 4, y), put_i32(p, 8, w), put_i32(p, 12, h);
}

GL_EXPORT void glScissor(GLint x, GLint y, GLsizei w, GLsizei h) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_SCISSOR, 16);
    if (p) put_i32(p, 0, x), put_i32(p, 4, y), put_i32(p, 8, w), put_i32(p, 12, h);
}

GL_EXPORT void glEnable(GLenum cap) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_ENABLE, 4);
    if (p) put_u32(p, 0, cap);
}

GL_EXPORT void glDisable(GLenum cap) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_DISABLE, 4);
    if (p) put_u32(p, 0, cap);
}

GL_EXPORT void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_CLEAR_COLOR, 16);
    if (p) put_f32(p, 0, r), put_f32(p, 4, g), put_f32(p, 8, b), put_f32(p, 12, a);
}

GL_EXPORT void glClearDepthf(GLfloat d) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_CLEAR_DEPTHF, 4);
    if (p) put_f32(p, 0, d);
}

GL_EXPORT void glClearStencil(GLint s) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_CLEAR_STENCIL, 4);
    if (p) put_i32(p, 0, s);
}

GL_EXPORT void glClear(GLbitfield mask) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_CLEAR, 4);
    if (p) put_u32(p, 0, mask);
}

GL_EXPORT void glBlendFunc(GLenum sf, GLenum df) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_BLEND_FUNC, 8);
    if (p) put_u32(p, 0, sf), put_u32(p, 4, df);
}

GL_EXPORT void glDepthFunc(GLenum func) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_DEPTH_FUNC, 4);
    if (p) put_u32(p, 0, func);
}

GL_EXPORT void glCullFace(GLenum mode) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_CULL_FACE, 4);
    if (p) put_u32(p, 0, mode);
}

GL_EXPORT void glGenRenderbuffers(GLsizei n, GLuint *names) { gen_objects(GLES_OP_GEN_RENDERBUFFERS, n, names); }
GL_EXPORT void glDeleteRenderbuffers(GLsizei n, const GLuint *names) { delete_objects(GLES_OP_DELETE_RENDERBUFFERS, n, names); }
GL_EXPORT void glBindRenderbuffer(GLenum target, GLuint name) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_BIND_RENDERBUFFER, 8);
    if (p) put_u32(p, 0, target), put_u32(p, 4, name);
}
GL_EXPORT void glRenderbufferStorage(GLenum target, GLenum fmt, GLsizei w, GLsizei h) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_RENDERBUFFER_STORAGE, 16);
    if (p) put_u32(p, 0, target), put_u32(p, 4, fmt), put_i32(p, 8, w), put_i32(p, 12, h);
}

GL_EXPORT void glGenFramebuffers(GLsizei n, GLuint *names) { gen_objects(GLES_OP_GEN_FRAMEBUFFERS, n, names); }
GL_EXPORT void glDeleteFramebuffers(GLsizei n, const GLuint *names) { delete_objects(GLES_OP_DELETE_FRAMEBUFFERS, n, names); }
GL_EXPORT void glBindFramebuffer(GLenum target, GLuint name) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    if (name == 0 && c->default_fbo) name = c->default_fbo;
    if (target == 0x8D40 /* GL_FRAMEBUFFER */ || target == 0x8CA9 /* GL_DRAW_FRAMEBUFFER */)
        c->bound_fbo = name;
    unsigned char *p = begin_cmd(c, GLES_OP_BIND_FRAMEBUFFER, 8);
    if (p) put_u32(p, 0, target), put_u32(p, 4, name);
}
GL_EXPORT void glFramebufferRenderbuffer(GLenum target, GLenum att, GLenum rbt, GLuint rb) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_FRAMEBUFFER_RENDERBUFFER, 16);
    if (p) put_u32(p, 0, target), put_u32(p, 4, att), put_u32(p, 8, rbt), put_u32(p, 12, rb);
}
GL_EXPORT void glFramebufferTexture2D(GLenum target, GLenum att, GLenum tt, GLuint tex, GLint level) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_FRAMEBUFFER_TEXTURE_2D, 20);
    if (p) put_u32(p, 0, target), put_u32(p, 4, att), put_u32(p, 8, tt), put_u32(p, 12, tex), put_i32(p, 16, level);
}
GL_EXPORT GLenum glCheckFramebufferStatus(GLenum target) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return 0;
    unsigned char *p = begin_cmd(c, GLES_OP_CHECK_FRAMEBUFFER_STATUS, 4);
    if (!p) return 0;
    put_u32(p, 0, target);
    if (submit_cmds(c, 1) < 0) return 0;
    uint32_t st = 0;
    gles_memcpy(&st, c->reply, 4);
    return st;
}

GL_EXPORT GLuint glCreateShader(GLenum type) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return 0;
    GLuint id = c->next_id++;
    unsigned char *p = begin_cmd(c, GLES_OP_CREATE_SHADER, 8);
    if (p) put_u32(p, 0, type), put_u32(p, 4, id);
    return id;
}
GL_EXPORT void glDeleteShader(GLuint shader) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_DELETE_SHADER, 4);
    if (p) put_u32(p, 0, shader);
}
GL_EXPORT void glShaderSource(GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || count <= 0 || !string) return;
    size_t total = 0;
    for (GLsizei i = 0; i < count; ++i) {
        size_t l = (length && length[i] >= 0) ? (size_t)length[i] : gles_strlen(string[i]);
        total += l;
    }
    unsigned char *p = begin_cmd(c, GLES_OP_SHADER_SOURCE, 8 + total);
    if (!p) return;
    put_u32(p, 0, shader);
    put_u32(p, 4, (uint32_t)total);
    size_t off = 8;
    for (GLsizei i = 0; i < count; ++i) {
        size_t l = (length && length[i] >= 0) ? (size_t)length[i] : gles_strlen(string[i]);
        if (l) gles_memcpy(p + off, string[i], l);
        off += l;
    }
}
GL_EXPORT void glCompileShader(GLuint shader) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_COMPILE_SHADER, 4);
    if (p) put_u32(p, 0, shader);
}
GL_EXPORT void glGetShaderiv(GLuint shader, GLenum pname, GLint *params) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || !params) return;
    unsigned char *p = begin_cmd(c, GLES_OP_GET_SHADERIV, 8);
    if (!p) return;
    put_u32(p, 0, shader), put_u32(p, 4, pname);
    if (submit_cmds(c, 1) < 0) return;
    gles_memcpy(params, c->reply, 4);
}
GL_EXPORT void glGetShaderInfoLog(GLuint shader, GLsizei max_len, GLsizei *length, GLchar *log) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || max_len <= 0 || !log) return;
    unsigned char *p = begin_cmd(c, GLES_OP_GET_SHADER_INFO_LOG, 8);
    if (!p) return;
    put_u32(p, 0, shader), put_u32(p, 4, (uint32_t)max_len);
    if (submit_cmds(c, 1) < 0) return;
    uint32_t got = 0;
    gles_memcpy(&got, c->reply, 4);
    if (got > (uint32_t)max_len) got = (uint32_t)max_len;
    if (got) gles_memcpy(log, c->reply + 4, got);
    log[got ? got - 1 : 0] = 0;
    if (length) *length = got ? (GLsizei)(got - 1) : 0;
}

GL_EXPORT GLuint glCreateProgram(void) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return 0;
    GLuint id = c->next_id++;
    unsigned char *p = begin_cmd(c, GLES_OP_CREATE_PROGRAM, 4);
    if (p) put_u32(p, 0, id);
    return id;
}
GL_EXPORT void glDeleteProgram(GLuint prog) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_DELETE_PROGRAM, 4);
    if (p) put_u32(p, 0, prog);
}
GL_EXPORT void glAttachShader(GLuint prog, GLuint shader) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_ATTACH_SHADER, 8);
    if (p) put_u32(p, 0, prog), put_u32(p, 4, shader);
}
GL_EXPORT void glDetachShader(GLuint prog, GLuint shader) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_DETACH_SHADER, 8);
    if (p) put_u32(p, 0, prog), put_u32(p, 4, shader);
}
GL_EXPORT void glLinkProgram(GLuint prog) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_LINK_PROGRAM, 4);
    if (p) put_u32(p, 0, prog);
}
GL_EXPORT void glGetProgramiv(GLuint prog, GLenum pname, GLint *params) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || !params) return;
    unsigned char *p = begin_cmd(c, GLES_OP_GET_PROGRAMIV, 8);
    if (!p) return;
    put_u32(p, 0, prog), put_u32(p, 4, pname);
    if (submit_cmds(c, 1) < 0) return;
    gles_memcpy(params, c->reply, 4);
}
GL_EXPORT void glGetProgramInfoLog(GLuint prog, GLsizei max_len, GLsizei *length, GLchar *log) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || max_len <= 0 || !log) return;
    unsigned char *p = begin_cmd(c, GLES_OP_GET_PROGRAM_INFO_LOG, 8);
    if (!p) return;
    put_u32(p, 0, prog), put_u32(p, 4, (uint32_t)max_len);
    if (submit_cmds(c, 1) < 0) return;
    uint32_t got = 0;
    gles_memcpy(&got, c->reply, 4);
    if (got > (uint32_t)max_len) got = (uint32_t)max_len;
    if (got) gles_memcpy(log, c->reply + 4, got);
    log[got ? got - 1 : 0] = 0;
    if (length) *length = got ? (GLsizei)(got - 1) : 0;
}
GL_EXPORT void glUseProgram(GLuint prog) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_USE_PROGRAM, 4);
    if (p) put_u32(p, 0, prog);
}
GL_EXPORT GLint glGetUniformLocation(GLuint prog, const GLchar *name) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || !name) return -1;
    size_t nlen = gles_strlen(name);
    unsigned char *p = begin_cmd(c, GLES_OP_GET_UNIFORM_LOCATION, 8 + nlen);
    if (!p) return -1;
    put_u32(p, 0, prog), put_u32(p, 4, (uint32_t)nlen);
    gles_memcpy(p + 8, name, nlen);
    if (submit_cmds(c, 1) < 0) return -1;
    int32_t loc = -1;
    gles_memcpy(&loc, c->reply, 4);
    return loc;
}
GL_EXPORT GLint glGetAttribLocation(GLuint prog, const GLchar *name) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || !name) return -1;
    size_t nlen = gles_strlen(name);
    unsigned char *p = begin_cmd(c, GLES_OP_GET_ATTRIB_LOCATION, 8 + nlen);
    if (!p) return -1;
    put_u32(p, 0, prog), put_u32(p, 4, (uint32_t)nlen);
    gles_memcpy(p + 8, name, nlen);
    if (submit_cmds(c, 1) < 0) return -1;
    int32_t loc = -1;
    gles_memcpy(&loc, c->reply, 4);
    return loc;
}
GL_EXPORT void glUniform1i(GLint loc, GLint v0) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_UNIFORM1I, 8);
    if (p) put_i32(p, 0, loc), put_i32(p, 4, v0);
}
GL_EXPORT void glUniform1f(GLint loc, GLfloat v0) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_UNIFORM1F, 8);
    if (p) put_i32(p, 0, loc), put_f32(p, 4, v0);
}
GL_EXPORT void glUniform2f(GLint loc, GLfloat v0, GLfloat v1) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_UNIFORM2F, 12);
    if (p) put_i32(p, 0, loc), put_f32(p, 4, v0), put_f32(p, 8, v1);
}
GL_EXPORT void glUniform3f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_UNIFORM3F, 16);
    if (p) put_i32(p, 0, loc), put_f32(p, 4, v0), put_f32(p, 8, v1), put_f32(p, 12, v2);
}
GL_EXPORT void glUniform4f(GLint loc, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_UNIFORM4F, 20);
    if (p) put_i32(p, 0, loc), put_f32(p, 4, v0), put_f32(p, 8, v1), put_f32(p, 12, v2), put_f32(p, 16, v3);
}
GL_EXPORT void glUniformMatrix4fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *val) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || count <= 0 || !val) return;
    size_t bytes = (size_t)count * 16 * sizeof(float);
    unsigned char *p = begin_cmd(c, GLES_OP_UNIFORM_MATRIX4FV, 12 + bytes);
    if (!p) return;
    put_i32(p, 0, loc), put_i32(p, 4, count), put_u32(p, 8, transpose ? 1u : 0u);
    gles_memcpy(p + 12, val, bytes);
}

enum { MAP_SLOTS = 12, BUF_SIZE_SLOTS = 1024 };
typedef struct {
    GLenum target;
    GLuint id;
    void *ptr;
    size_t map_len;
    GLintptr offset;
    GLsizeiptr length;
    GLbitfield access;
} VmiaBufMap;
static VmiaBufMap g_buf_maps[MAP_SLOTS];
static struct { GLuint id; GLsizeiptr size; } g_buf_sizes[BUF_SIZE_SLOTS];

static VmiaBufMap *buf_slot(GLenum target) {
    for (int i = 0; i < MAP_SLOTS; ++i)
        if (g_buf_maps[i].target == target) return &g_buf_maps[i];
    for (int i = 0; i < MAP_SLOTS; ++i)
        if (g_buf_maps[i].target == 0) { g_buf_maps[i].target = target; return &g_buf_maps[i]; }
    return &g_buf_maps[0];
}
static void buf_record_size(GLuint id, GLsizeiptr size) {
    if (!id) return;
    g_buf_sizes[id % BUF_SIZE_SLOTS].id = id;
    g_buf_sizes[id % BUF_SIZE_SLOTS].size = size;
}
static GLsizeiptr buf_lookup_size(GLuint id) {
    if (id && g_buf_sizes[id % BUF_SIZE_SLOTS].id == id && g_buf_sizes[id % BUF_SIZE_SLOTS].size > 0)
        return g_buf_sizes[id % BUF_SIZE_SLOTS].size;
    return 65536;
}

GL_EXPORT void glGenBuffers(GLsizei n, GLuint *names) { gen_objects(GLES_OP_GEN_BUFFERS, n, names); }
GL_EXPORT void glDeleteBuffers(GLsizei n, const GLuint *names) { delete_objects(GLES_OP_DELETE_BUFFERS, n, names); }
GL_EXPORT void glBindBuffer(GLenum target, GLuint name) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    buf_slot(target)->id = name;
    unsigned char *p = begin_cmd(c, GLES_OP_BIND_BUFFER, 8);
    if (p) put_u32(p, 0, target), put_u32(p, 4, name);
}
GL_EXPORT void glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || offset < 0 || size <= 0 || !data) return;
    const size_t max_chunk = (CMD_BUF_CAP - 64u) & ~(size_t)3u;
    const unsigned char *src = (const unsigned char *)data;
    size_t done = 0;
    size_t total = (size_t)size;
    while (done < total) {
        size_t take = total - done;
        if (take > max_chunk) take = max_chunk;
        unsigned char *p = begin_cmd(c, GLES_OP_BUFFER_SUB_DATA, 12 + take);
        if (!p) return;
        put_u32(p, 0, target), put_u32(p, 4, (uint32_t)(offset + (GLintptr)done)), put_u32(p, 8, (uint32_t)take);
        gles_memcpy(p + 12, src + done, take);
        done += take;
    }
}
GL_EXPORT void glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || size < 0) return;
    buf_record_size(buf_slot(target)->id, size);
    size_t dlen = data ? (size_t)size : 0;
    if (dlen > CMD_BUF_CAP - 64u) {
        unsigned char *p = begin_cmd(c, GLES_OP_BUFFER_DATA, 16);
        if (!p) return;
        put_u32(p, 0, target), put_u32(p, 4, (uint32_t)size), put_u32(p, 8, usage), put_u32(p, 12, 0u);
        glBufferSubData(target, 0, size, data);
        return;
    }
    unsigned char *p = begin_cmd(c, GLES_OP_BUFFER_DATA, 16 + dlen);
    if (!p) return;
    put_u32(p, 0, target), put_u32(p, 4, (uint32_t)size), put_u32(p, 8, usage), put_u32(p, 12, data ? 1u : 0u);
    if (dlen) gles_memcpy(p + 16, data, dlen);
}
GL_EXPORT void *glMapBufferRange(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) {
    if (length <= 0 || offset < 0) return NULL;
    VmiaBufMap *m = buf_slot(target);
    if (m->ptr) { sys_munmap(m->ptr, m->map_len); m->ptr = NULL; }
    size_t map_len = ((size_t)length + 4095u) & ~(size_t)4095u;
    void *ptr = sys_mmap(NULL, map_len, GLES_PROT_READ | GLES_PROT_WRITE,
                         GLES_MAP_PRIVATE | GLES_MAP_ANONYMOUS, -1, 0);
    if ((intptr_t)ptr < 0 || !ptr) return NULL;
    m->ptr = ptr;
    m->map_len = map_len;
    m->offset = offset;
    m->length = length;
    m->access = access;
    return ptr;
}
GL_EXPORT void *glMapBuffer(GLenum target, GLenum access) {
    VmiaBufMap *m = buf_slot(target);
    GLbitfield bits = (access == 0x88B8 /* GL_READ_ONLY */) ? 0x0001u : 0x0002u;
    return glMapBufferRange(target, 0, buf_lookup_size(m->id), bits);
}
GL_EXPORT void glFlushMappedBufferRange(GLenum target, GLintptr offset, GLsizeiptr length) {
    VmiaBufMap *m = buf_slot(target);
    if (!m->ptr || offset < 0 || length <= 0 || offset + length > m->length) return;
    glBufferSubData(target, m->offset + offset, length, (const unsigned char *)m->ptr + offset);
}
GL_EXPORT GLboolean glUnmapBuffer(GLenum target) {
    VmiaBufMap *m = buf_slot(target);
    if (!m->ptr) return 0;
    if ((m->access & 0x0002u) && !(m->access & 0x0010u /* GL_MAP_FLUSH_EXPLICIT_BIT */)) {
        glBufferSubData(target, m->offset, m->length, m->ptr);
    }
    sys_munmap(m->ptr, m->map_len);
    m->ptr = NULL;
    return 1;
}

GL_EXPORT void glGenVertexArrays(GLsizei n, GLuint *names) { gen_objects(GLES_OP_GEN_VERTEX_ARRAYS, n, names); }
GL_EXPORT void glDeleteVertexArrays(GLsizei n, const GLuint *names) { delete_objects(GLES_OP_DELETE_VERTEX_ARRAYS, n, names); }
GL_EXPORT void glBindVertexArray(GLuint name) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_BIND_VERTEX_ARRAY, 4);
    if (p) put_u32(p, 0, name);
}
GL_EXPORT void glEnableVertexAttribArray(GLuint index) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_ENABLE_VERTEX_ATTRIB_ARRAY, 4);
    if (p) put_u32(p, 0, index);
}
GL_EXPORT void glDisableVertexAttribArray(GLuint index) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_DISABLE_VERTEX_ATTRIB_ARRAY, 4);
    if (p) put_u32(p, 0, index);
}
GL_EXPORT void glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean norm, GLsizei stride, const void *ptr) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_VERTEX_ATTRIB_POINTER, 28);
    if (p) {
        put_u32(p, 0, index), put_i32(p, 4, size), put_u32(p, 8, type), put_u32(p, 12, norm ? 1u : 0u);
        put_i32(p, 16, stride), put_u64(p, 20, (uint64_t)(uintptr_t)ptr);
    }
}

GL_EXPORT void glGenTextures(GLsizei n, GLuint *names) { gen_objects(GLES_OP_GEN_TEXTURES, n, names); }
GL_EXPORT void glDeleteTextures(GLsizei n, const GLuint *names) { delete_objects(GLES_OP_DELETE_TEXTURES, n, names); }
GL_EXPORT void glBindTexture(GLenum target, GLuint name) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    c->bound_tex_id = name;
    unsigned char *p = begin_cmd(c, GLES_OP_BIND_TEXTURE, 8);
    if (p) put_u32(p, 0, target), put_u32(p, 4, name);
}
GL_EXPORT void glActiveTexture(GLenum tex) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_ACTIVE_TEXTURE, 4);
    if (p) put_u32(p, 0, tex);
}
GL_EXPORT void glTexParameteri(GLenum target, GLenum pname, GLint param) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_TEX_PARAMETERI, 12);
    if (p) put_u32(p, 0, target), put_u32(p, 4, pname), put_i32(p, 8, param);
}

static size_t pixel_bytes(GLenum fmt, GLenum type, GLsizei w, GLsizei h) {
    if (w <= 0 || h <= 0) return 0;
    size_t comps = (fmt == 0x1908 /* RGBA */ || fmt == 0x80E1 /* BGRA */) ? 4
                 : (fmt == 0x1907 /* RGB */ || fmt == 0x80E0 /* BGR */) ? 3
                 : (fmt == 0x190A /* LUMINANCE_ALPHA */ || fmt == 0x8227 /* RG */) ? 2 : 1;
    size_t bpc = (type == 0x1406 /* FLOAT */) ? 4 : (type == 0x1403 /* USHORT */) ? 2 : 1;
    return (size_t)w * (size_t)h * comps * bpc;
}

static void unpack_pixel_rows(const VmiaGlesCtx *c, unsigned char *dst, const void *pixels,
                              GLenum fmt, GLenum type, GLsizei w, GLsizei row_start, GLsizei strip_rows) {
    size_t bpp = pixel_bytes(fmt, type, 1, 1);
    size_t row_bytes = bpp * (size_t)w;
    size_t row_px = c->unpack_row_len > 0 ? (size_t)c->unpack_row_len : (size_t)w;
    size_t align = (c->unpack_align == 1 || c->unpack_align == 2 || c->unpack_align == 4 || c->unpack_align == 8)
                 ? (size_t)c->unpack_align : 4u;
    size_t src_stride = (row_px * bpp + align - 1u) & ~(align - 1u);
    size_t skip_off = (size_t)c->unpack_skip_rows * src_stride + (size_t)c->unpack_skip_px * bpp;
    const unsigned char *src = (const unsigned char *)pixels + skip_off + (size_t)row_start * src_stride;
    if (src_stride == row_bytes) {
        gles_memcpy(dst, src, row_bytes * (size_t)strip_rows);
    } else {
        for (GLsizei r = 0; r < strip_rows; ++r) {
            gles_memcpy(dst + (size_t)r * row_bytes, src + (size_t)r * src_stride, row_bytes);
        }
    }
}

GL_EXPORT void glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h,
                               GLenum fmt, GLenum type, const void *pixels) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || !pixels || w <= 0 || h <= 0) return;
    size_t row_bytes = pixel_bytes(fmt, type, w, 1);
    if (!row_bytes) return;
    size_t max_payload = CMD_BUF_CAP - 64u;
    GLsizei rows_per_strip = (GLsizei)(max_payload / row_bytes);
    if (rows_per_strip < 1) rows_per_strip = 1;
    for (GLsizei row = 0; row < h; row += rows_per_strip) {
        GLsizei strip = h - row;
        if (strip > rows_per_strip) strip = rows_per_strip;
        size_t dlen = (size_t)strip * row_bytes;
        unsigned char *p = begin_cmd(c, GLES_OP_TEX_SUB_IMAGE_2D, 36 + dlen);
        if (!p) return;
        put_u32(p, 0, target), put_i32(p, 4, level), put_i32(p, 8, x), put_i32(p, 12, y + row), put_i32(p, 16, w);
        put_i32(p, 20, strip), put_u32(p, 24, fmt), put_u32(p, 28, type), put_u32(p, 32, (uint32_t)dlen);
        unpack_pixel_rows(c, p + 36, pixels, fmt, type, w, row, strip);
    }
}

GL_EXPORT void glTexImage2D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h, GLint border,
                            GLenum fmt, GLenum type, const void *pixels) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    if (level == 0 && w > 0 && h > 0) {
        c->tex_w[c->bound_tex_id & 255u] = w;
        c->tex_h[c->bound_tex_id & 255u] = h;
    }
    size_t dlen = pixels ? pixel_bytes(fmt, type, w, h) : 0;
    if (dlen > CMD_BUF_CAP - 64u) {
        unsigned char *p = begin_cmd(c, GLES_OP_TEX_IMAGE_2D, 36);
        if (!p) return;
        put_u32(p, 0, target), put_i32(p, 4, level), put_i32(p, 8, ifmt), put_i32(p, 12, w), put_i32(p, 16, h);
        put_i32(p, 20, border), put_u32(p, 24, fmt), put_u32(p, 28, type), put_u32(p, 32, 0u);
        glTexSubImage2D(target, level, 0, 0, w, h, fmt, type, pixels);
        return;
    }
    unsigned char *p = begin_cmd(c, GLES_OP_TEX_IMAGE_2D, 36 + dlen);
    if (!p) return;
    put_u32(p, 0, target), put_i32(p, 4, level), put_i32(p, 8, ifmt), put_i32(p, 12, w), put_i32(p, 16, h);
    put_i32(p, 20, border), put_u32(p, 24, fmt), put_u32(p, 28, type), put_u32(p, 32, (uint32_t)dlen);
    if (dlen) unpack_pixel_rows(c, p + 36, pixels, fmt, type, w, 0, h);
}

GL_EXPORT void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_DRAW_ARRAYS, 12);
    if (p) put_u32(p, 0, mode), put_i32(p, 4, first), put_i32(p, 8, count);
}

GL_EXPORT void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void *indices) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_DRAW_ELEMENTS, 20);
    if (p) put_u32(p, 0, mode), put_i32(p, 4, count), put_u32(p, 8, type), put_u64(p, 12, (uint64_t)(uintptr_t)indices);
}

GL_EXPORT void glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, void *pixels) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || !pixels || w <= 0 || h <= 0) return;
    size_t bytes = pixel_bytes(fmt, type, w, h);
    if (bytes + 4 > REPLY_BLOB_SIZE) return;
    unsigned char *p = begin_cmd(c, GLES_OP_READ_PIXELS, 28);
    if (!p) return;
    put_i32(p, 0, x), put_i32(p, 4, y), put_i32(p, 8, w), put_i32(p, 12, h);
    put_u32(p, 16, fmt), put_u32(p, 20, type), put_u32(p, 24, (uint32_t)bytes);
    if (submit_cmds(c, 1) < 0) return;
    uint32_t got = 0;
    gles_memcpy(&got, c->reply, 4);
    if (got > bytes) got = (uint32_t)bytes;
    if (got) gles_memcpy(pixels, c->reply + 4, got);
}

// ---- Additional GL 3.3 / GLES 3.0 entrypoints (used by desktop GLAD / OrcaSlicer) ----

GL_EXPORT void glUniform2fv(GLint loc, GLsizei count, const GLfloat *v) {
    if (count >= 1 && v) glUniform2f(loc, v[0], v[1]);
}
GL_EXPORT void glUniform3fv(GLint loc, GLsizei count, const GLfloat *v) {
    if (count >= 1 && v) glUniform3f(loc, v[0], v[1], v[2]);
}
GL_EXPORT void glUniform4fv(GLint loc, GLsizei count, const GLfloat *v) {
    if (count >= 1 && v) glUniform4f(loc, v[0], v[1], v[2], v[3]);
}
GL_EXPORT void glUniform2iv(GLint loc, GLsizei count, const GLint *v) { (void)loc; (void)count; (void)v; }
GL_EXPORT void glUniform3iv(GLint loc, GLsizei count, const GLint *v) { (void)loc; (void)count; (void)v; }
GL_EXPORT void glUniform4iv(GLint loc, GLsizei count, const GLint *v) { (void)loc; (void)count; (void)v; }
GL_EXPORT void glUniformMatrix3fv(GLint loc, GLsizei count, GLboolean transpose, const GLfloat *val) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || count <= 0 || !val) return;
    size_t bytes = (size_t)count * 9u * sizeof(float);
    unsigned char *p = begin_cmd(c, GLES_OP_UNIFORM_MATRIX3FV, 12 + bytes);
    if (!p) return;
    put_i32(p, 0, loc), put_i32(p, 4, count), put_u32(p, 8, transpose ? 1u : 0u);
    gles_memcpy(p + 12, val, bytes);
}
GL_EXPORT void glClearDepth(double d) { glClearDepthf((GLfloat)d); }
GL_EXPORT void glBlendFuncSeparate(GLenum sr, GLenum dr, GLenum sa, GLenum da) {
    (void)sa; (void)da; glBlendFunc(sr, dr);
}
GL_EXPORT void glBlendEquation(GLenum mode) { (void)mode; }
GL_EXPORT void glBlendEquationSeparate(GLenum mrgb, GLenum ma) { (void)mrgb; (void)ma; }
GL_EXPORT void glDepthMask(GLboolean flag) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_DEPTH_MASK, 4);
    if (p) put_u32(p, 0, flag ? 1u : 0u);
}
GL_EXPORT void glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_COLOR_MASK, 16);
    if (p) put_u32(p, 0, r ? 1u : 0u), put_u32(p, 4, g ? 1u : 0u), put_u32(p, 8, b ? 1u : 0u), put_u32(p, 12, a ? 1u : 0u);
}
GL_EXPORT void glFrontFace(GLenum mode) { (void)mode; }
GL_EXPORT void glPolygonMode(GLenum face, GLenum mode) { (void)face; (void)mode; }
GL_EXPORT void glPolygonOffset(GLfloat factor, GLfloat units) { (void)factor; (void)units; }
GL_EXPORT void glLineWidth(GLfloat w) { (void)w; }
GL_EXPORT void glLineStipple(GLint factor, uint16_t pattern) { (void)factor; (void)pattern; }
GL_EXPORT void glPixelStorei(GLenum pname, GLint param) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    if (pname == 0x0CF5 /* GL_UNPACK_ALIGNMENT */) c->unpack_align = (param == 1 || param == 2 || param == 4 || param == 8) ? param : 4;
    else if (pname == 0x0CF2 /* GL_UNPACK_ROW_LENGTH */) c->unpack_row_len = param > 0 ? param : 0;
    else if (pname == 0x0CF3 /* GL_UNPACK_SKIP_ROWS */) c->unpack_skip_rows = param > 0 ? param : 0;
    else if (pname == 0x0CF4 /* GL_UNPACK_SKIP_PIXELS */) c->unpack_skip_px = param > 0 ? param : 0;
}
GL_EXPORT void glHint(GLenum target, GLenum mode) { (void)target; (void)mode; }
GL_EXPORT void glStencilFunc(GLenum func, GLint ref, GLuint mask) { (void)func; (void)ref; (void)mask; }
GL_EXPORT void glStencilMask(GLuint mask) { (void)mask; }
GL_EXPORT void glStencilOp(GLenum fail, GLenum zfail, GLenum zpass) { (void)fail; (void)zfail; (void)zpass; }
GL_EXPORT void glStencilOpSeparate(GLenum face, GLenum sf, GLenum df, GLenum dp) {
    (void)face; (void)sf; (void)df; (void)dp;
}
GL_EXPORT void glGenerateMipmap(GLenum target) { (void)target; }
GL_EXPORT void glDrawBuffer(GLenum buf) { (void)buf; }
GL_EXPORT void glDrawBuffers(GLsizei n, const GLenum *bufs) { (void)n; (void)bufs; }
GL_EXPORT void glReadBuffer(GLenum src) { (void)src; }
GL_EXPORT void glBlitFramebuffer(GLint sx0, GLint sy0, GLint sx1, GLint sy1,
                                 GLint dx0, GLint dy0, GLint dx1, GLint dy1,
                                 GLbitfield mask, GLenum filter) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_BLIT_FRAMEBUFFER, 40);
    if (!p) return;
    put_i32(p, 0, sx0), put_i32(p, 4, sy0), put_i32(p, 8, sx1), put_i32(p, 12, sy1);
    put_i32(p, 16, dx0), put_i32(p, 20, dy0), put_i32(p, 24, dx1), put_i32(p, 28, dy1);
    put_u32(p, 32, mask), put_u32(p, 36, filter);
}
GL_EXPORT void *glFenceSync(GLenum condition, GLbitfield flags) {
    (void)condition; (void)flags;
    return (void *)(uintptr_t)1;
}
GL_EXPORT GLenum glClientWaitSync(void *sync, GLbitfield flags, uint64_t timeout) {
    (void)sync; (void)flags; (void)timeout;
    return 0x911A /* GL_ALREADY_SIGNALED */;
}
GL_EXPORT void glWaitSync(void *sync, GLbitfield flags, uint64_t timeout) {
    (void)sync; (void)flags; (void)timeout;
}
GL_EXPORT void glDeleteSync(void *sync) { (void)sync; }
GL_EXPORT GLboolean glIsSync(void *sync) { return sync != NULL ? 1 : 0; }
GL_EXPORT void glDrawElementsBaseVertex(GLenum mode, GLsizei count, GLenum type, const void *indices, GLint basevertex) {
    (void)basevertex;
    glDrawElements(mode, count, type, indices);
}
GL_EXPORT void glDrawElementsInstancedBaseVertex(GLenum mode, GLsizei count, GLenum type, const void *indices,
                                                 GLsizei instancecount, GLint basevertex) {
    (void)basevertex;
    if (instancecount >= 1) glDrawElements(mode, count, type, indices);
}
GL_EXPORT void glDrawRangeElementsBaseVertex(GLenum mode, GLuint start, GLuint end, GLsizei count,
                                             GLenum type, const void *indices, GLint basevertex) {
    (void)start; (void)end; (void)basevertex;
    glDrawElements(mode, count, type, indices);
}
GL_EXPORT void glDrawArraysInstancedBaseInstance(GLenum mode, GLint first, GLsizei count,
                                                 GLsizei instancecount, GLuint baseinstance) {
    (void)baseinstance;
    if (instancecount >= 1) glDrawArrays(mode, first, count);
}
GL_EXPORT void glDrawElementsInstancedBaseInstance(GLenum mode, GLsizei count, GLenum type, const void *indices,
                                                   GLsizei instancecount, GLuint baseinstance) {
    (void)baseinstance;
    if (instancecount >= 1) glDrawElements(mode, count, type, indices);
}
GL_EXPORT GLuint glGetUniformBlockIndex(GLuint program, const GLchar *name) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || !name) return 0xFFFFFFFFu;
    size_t nlen = gles_strlen(name);
    if (nlen >= 256u) return 0xFFFFFFFFu;
    unsigned char *p = begin_cmd(c, GLES_OP_GET_UNIFORM_BLOCK_INDEX, 8 + nlen);
    if (!p) return 0xFFFFFFFFu;
    put_u32(p, 0, program), put_u32(p, 4, (uint32_t)nlen);
    if (nlen) gles_memcpy(p + 8, name, nlen);
    if (submit_cmds(c, 1) < 0) return 0xFFFFFFFFu;
    uint32_t idx = 0xFFFFFFFFu;
    gles_memcpy(&idx, c->reply, 4);
    return idx;
}
GL_EXPORT void glUniformBlockBinding(GLuint program, GLuint block_idx, GLuint binding) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_UNIFORM_BLOCK_BINDING, 12);
    if (p) put_u32(p, 0, program), put_u32(p, 4, block_idx), put_u32(p, 8, binding);
}
GL_EXPORT void glBindBufferRange(GLenum target, GLuint index, GLuint buffer, GLintptr offset, GLsizeiptr size) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_BIND_BUFFER_RANGE, 28);
    if (p) {
        put_u32(p, 0, target), put_u32(p, 4, index), put_u32(p, 8, buffer);
        put_u64(p, 12, (uint64_t)offset), put_u64(p, 20, (uint64_t)size);
    }
}
GL_EXPORT void glBindBufferBase(GLenum target, GLuint index, GLuint buffer) {
    glBindBufferRange(target, index, buffer, 0, 0);
}
GL_EXPORT void glCopyBufferSubData(GLenum read_target, GLenum write_target,
                                   GLintptr read_off, GLintptr write_off, GLsizeiptr size) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || read_off < 0 || write_off < 0 || size <= 0) return;
    unsigned char *p = begin_cmd(c, GLES_OP_COPY_BUFFER_SUB_DATA, 32);
    if (p) {
        put_u32(p, 0, read_target), put_u32(p, 4, write_target);
        put_u64(p, 8, (uint64_t)read_off), put_u64(p, 16, (uint64_t)write_off), put_u64(p, 24, (uint64_t)size);
    }
}
GL_EXPORT void glRenderbufferStorageMultisample(GLenum target, GLsizei samples, GLenum fmt, GLsizei w, GLsizei h) {
    (void)samples; glRenderbufferStorage(target, fmt, w, h);
}
GL_EXPORT void glTexImage2DMultisample(GLenum target, GLsizei samples, GLenum fmt, GLsizei w, GLsizei h, GLboolean fixed) {
    (void)target; (void)samples; (void)fixed;
    glTexImage2D(0x0DE1 /* GL_TEXTURE_2D */, 0, (GLint)fmt, w, h, 0, 0x1908 /* GL_RGBA */, 0x1401 /* GL_UNSIGNED_BYTE */, NULL);
}
GL_EXPORT void glTexStorage1D(GLenum target, GLsizei levels, GLenum internalformat, GLsizei w) {
    (void)target; (void)levels;
    glTexImage2D(0x0DE1, 0, (GLint)internalformat, w, 1, 0, 0x1908, 0x1401, NULL);
}
GL_EXPORT void glTexStorage2D(GLenum target, GLsizei levels, GLenum internalformat, GLsizei w, GLsizei h) {
    (void)target; (void)levels;
    glTexImage2D(0x0DE1, 0, (GLint)internalformat, w, h, 0, 0x1908, 0x1401, NULL);
}
GL_EXPORT void glTexStorage3D(GLenum target, GLsizei levels, GLenum internalformat, GLsizei w, GLsizei h, GLsizei d) {
    (void)target; (void)levels; (void)d;
    glTexImage2D(0x0DE1, 0, (GLint)internalformat, w, h, 0, 0x1908, 0x1401, NULL);
}
GL_EXPORT void glTexStorage2DMultisample(GLenum target, GLsizei samples, GLenum internalformat, GLsizei w, GLsizei h, GLboolean fixed) {
    (void)target; (void)samples; (void)fixed;
    glTexImage2D(0x0DE1, 0, (GLint)internalformat, w, h, 0, 0x1908, 0x1401, NULL);
}
GL_EXPORT void glTexStorage3DMultisample(GLenum target, GLsizei samples, GLenum internalformat, GLsizei w, GLsizei h, GLsizei d, GLboolean fixed) {
    (void)target; (void)samples; (void)d; (void)fixed;
    glTexImage2D(0x0DE1, 0, (GLint)internalformat, w, h, 0, 0x1908, 0x1401, NULL);
}
GL_EXPORT void glTexParameterf(GLenum target, GLenum pname, GLfloat param) {
    glTexParameteri(target, pname, (GLint)param);
}
GL_EXPORT void glTexParameterfv(GLenum target, GLenum pname, const GLfloat *params) {
    if (params) glTexParameteri(target, pname, (GLint)params[0]);
}
GL_EXPORT void glTexParameteriv(GLenum target, GLenum pname, const GLint *params) {
    if (!params) return;
    if (pname == 0x8E46 /* GL_TEXTURE_SWIZZLE_RGBA */) {
        glTexParameteri(target, 0x8E42, params[0]);
        glTexParameteri(target, 0x8E43, params[1]);
        glTexParameteri(target, 0x8E44, params[2]);
        glTexParameteri(target, 0x8E45, params[3]);
    } else {
        glTexParameteri(target, pname, params[0]);
    }
}
GL_EXPORT void glCopyTexSubImage2D(GLenum target, GLint level, GLint xoff, GLint yoff, GLint x, GLint y, GLsizei w, GLsizei h) {
    (void)target; (void)level; (void)xoff; (void)yoff; (void)x; (void)y; (void)w; (void)h;
}
GL_EXPORT void glCompressedTexSubImage2D(GLenum target, GLint level, GLint xoff, GLint yoff, GLsizei w, GLsizei h,
                                         GLenum fmt, GLsizei sz, const void *data) {
    (void)target; (void)level; (void)xoff; (void)yoff; (void)w; (void)h; (void)fmt; (void)sz; (void)data;
}
GL_EXPORT void glDrawElementsInstanced(GLenum mode, GLsizei count, GLenum type, const void *indices, GLsizei primcount) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || primcount <= 0) return;
    unsigned char *p = begin_cmd(c, GLES_OP_DRAW_ELEMENTS_INSTANCED, 24);
    if (p) {
        put_u32(p, 0, mode), put_i32(p, 4, count), put_u32(p, 8, type);
        put_u64(p, 12, (uint64_t)(uintptr_t)indices), put_i32(p, 20, primcount);
    }
}
GL_EXPORT void glVertexAttribDivisor(GLuint index, GLuint divisor) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_VERTEX_ATTRIB_DIVISOR, 8);
    if (p) put_u32(p, 0, index), put_u32(p, 4, divisor);
}
GL_EXPORT void glGetFloatv(GLenum pname, GLfloat *params) {
    if (!params) return;
    switch (pname) {
    case 0x84FF /* GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT */:
    case 0x0B21 /* GL_LINE_WIDTH */:
    case 0x0B73 /* GL_DEPTH_CLEAR_VALUE */:
        params[0] = 1.0f;
        break;
    case 0x846E /* GL_ALIASED_LINE_WIDTH_RANGE */:
    case 0x0B22 /* GL_SMOOTH_LINE_WIDTH_RANGE */:
        params[0] = 1.0f;
        params[1] = 1.0f;
        break;
    default:
        params[0] = 0.0f;
        break;
    }
}
GL_EXPORT void glGetBooleanv(GLenum pname, GLboolean *params) { (void)pname; if (params) params[0] = 0; }
GL_EXPORT GLboolean glIsEnabled(GLenum cap) { (void)cap; return 0; }
GL_EXPORT void glGetFramebufferAttachmentParameteriv(GLenum target, GLenum attachment, GLenum pname, GLint *params) {
    (void)target; (void)attachment;
    if (!params) return;
    params[0] = (pname == 0x8216 /* GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE */) ? 24 : 8;
}
GL_EXPORT const GLubyte *glGetStringi(GLenum name, GLuint index) {
    static char ext_buf[128];
    if (name != 0x1F03 /* GL_EXTENSIONS */) return NULL;
    const char *s = (const char *)glGetString(0x1F03);
    if (!s) return NULL;
    GLuint cur = 0;
    while (*s) {
        while (*s == ' ') ++s;
        if (!*s) break;
        const char *start = s;
        while (*s && *s != ' ') ++s;
        if (cur == index) {
            size_t len = (size_t)(s - start);
            if (len >= sizeof(ext_buf)) len = sizeof(ext_buf) - 1;
            gles_memcpy(ext_buf, start, len);
            ext_buf[len] = '\0';
            return (const GLubyte *)ext_buf;
        }
        ++cur;
    }
    return NULL;
}
GL_EXPORT void glPolygonOffsetClamp(GLfloat factor, GLfloat units, GLfloat clamp) {
    (void)clamp;
    glPolygonOffset(factor, units);
}
GL_EXPORT void glFramebufferTexture(GLenum target, GLenum att, GLuint tex, GLint level) {
    glFramebufferTexture2D(target, att, 0x0DE1 /* GL_TEXTURE_2D */, tex, level);
}
GL_EXPORT void glFramebufferTexture1D(GLenum target, GLenum att, GLenum tt, GLuint tex, GLint level) {
    (void)tt;
    glFramebufferTexture2D(target, att, 0x0DE1 /* GL_TEXTURE_2D */, tex, level);
}
GL_EXPORT void glFramebufferTexture3D(GLenum target, GLenum att, GLenum tt, GLuint tex, GLint level, GLint zoffset) {
    (void)tt; (void)zoffset;
    glFramebufferTexture2D(target, att, 0x0DE1 /* GL_TEXTURE_2D */, tex, level);
}
GL_EXPORT void glTexImage1D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLint border,
                            GLenum fmt, GLenum type, const void *pixels) {
    (void)target;
    glTexImage2D(0x0DE1 /* GL_TEXTURE_2D */, level, ifmt, w, 1, border, fmt, type, pixels);
}
GL_EXPORT void glTexSubImage1D(GLenum target, GLint level, GLint x, GLsizei w,
                               GLenum fmt, GLenum type, const void *pixels) {
    (void)target;
    glTexSubImage2D(0x0DE1 /* GL_TEXTURE_2D */, level, x, 0, w, 1, fmt, type, pixels);
}
GL_EXPORT void glTexImage3D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h, GLsizei d,
                            GLint border, GLenum fmt, GLenum type, const void *pixels) {
    (void)target; (void)d;
    glTexImage2D(0x0DE1 /* GL_TEXTURE_2D */, level, ifmt, w, h, border, fmt, type, pixels);
}
GL_EXPORT void glTexSubImage3D(GLenum target, GLint level, GLint x, GLint y, GLint z,
                               GLsizei w, GLsizei h, GLsizei d, GLenum fmt, GLenum type, const void *pixels) {
    (void)target; (void)z; (void)d;
    glTexSubImage2D(0x0DE1 /* GL_TEXTURE_2D */, level, x, y, w, h, fmt, type, pixels);
}
GL_EXPORT void glGetTexImage(GLenum target, GLint level, GLenum fmt, GLenum type, void *pixels) {
    (void)target; (void)level;
    VmiaGlesCtx *c = current_ctx();
    if (!c || !pixels) return;
    GLsizei w = c->tex_w[c->bound_tex_id & 255u];
    GLsizei h = c->tex_h[c->bound_tex_id & 255u];
    if (w <= 0) w = 16;
    if (h <= 0) h = 16;
    glReadPixels(0, 0, w, h, fmt, type, pixels);
}
GL_EXPORT void glVertexAttrib4f(GLuint index, GLfloat x, GLfloat y, GLfloat z, GLfloat w) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_VERTEX_ATTRIB_4F, 20);
    if (p) put_u32(p, 0, index), put_f32(p, 4, x), put_f32(p, 8, y), put_f32(p, 12, z), put_f32(p, 16, w);
}
GL_EXPORT void glVertexAttrib4fv(GLuint index, const GLfloat *v) {
    if (v) glVertexAttrib4f(index, v[0], v[1], v[2], v[3]);
}
GL_EXPORT void glVertexAttrib3f(GLuint index, GLfloat x, GLfloat y, GLfloat z) {
    glVertexAttrib4f(index, x, y, z, 1.0f);
}
GL_EXPORT void glVertexAttrib3fv(GLuint index, const GLfloat *v) {
    if (v) glVertexAttrib4f(index, v[0], v[1], v[2], 1.0f);
}
GL_EXPORT void glVertexAttrib2f(GLuint index, GLfloat x, GLfloat y) {
    glVertexAttrib4f(index, x, y, 0.0f, 1.0f);
}
GL_EXPORT void glVertexAttrib2fv(GLuint index, const GLfloat *v) {
    if (v) glVertexAttrib4f(index, v[0], v[1], 0.0f, 1.0f);
}
GL_EXPORT void glVertexAttrib1f(GLuint index, GLfloat x) {
    glVertexAttrib4f(index, x, 0.0f, 0.0f, 1.0f);
}
GL_EXPORT void glVertexAttrib1fv(GLuint index, const GLfloat *v) {
    if (v) glVertexAttrib4f(index, v[0], 0.0f, 0.0f, 1.0f);
}
static GLuint sampler_seq = 1;
GL_EXPORT void glGenSamplers(GLsizei n, GLuint *ids) {
    for (GLsizei i = 0; i < n; ++i) if (ids) ids[i] = sampler_seq++;
}
GL_EXPORT void glDeleteSamplers(GLsizei n, const GLuint *ids) { (void)n; (void)ids; }
GL_EXPORT void glBindSampler(GLuint unit, GLuint sampler) { (void)unit; (void)sampler; }
GL_EXPORT void glSamplerParameteri(GLuint sampler, GLenum pname, GLint param) { (void)sampler; (void)pname; (void)param; }
GL_EXPORT void glSamplerParameterf(GLuint sampler, GLenum pname, GLfloat param) { (void)sampler; (void)pname; (void)param; }
GL_EXPORT void glSamplerParameteriv(GLuint sampler, GLenum pname, const GLint *params) { (void)sampler; (void)pname; (void)params; }
GL_EXPORT void glSamplerParameterfv(GLuint sampler, GLenum pname, const GLfloat *params) { (void)sampler; (void)pname; (void)params; }
GL_EXPORT GLboolean glIsSampler(GLuint id) { return id != 0; }
GL_EXPORT void glBlendEquationi(GLuint buf, GLenum mode) { if (buf == 0) glBlendEquation(mode); }
GL_EXPORT void glBlendEquationSeparatei(GLuint buf, GLenum rgb, GLenum a) { if (buf == 0) glBlendEquationSeparate(rgb, a); }
GL_EXPORT void glBlendFunci(GLuint buf, GLenum s, GLenum d) { if (buf == 0) glBlendFunc(s, d); }
GL_EXPORT void glBlendFuncSeparatei(GLuint buf, GLenum sr, GLenum dr, GLenum sa, GLenum da) {
    if (buf == 0) glBlendFuncSeparate(sr, dr, sa, da);
}
GL_EXPORT void glEnablei(GLenum cap, GLuint index) { if (index == 0) glEnable(cap); }
GL_EXPORT void glDisablei(GLenum cap, GLuint index) { if (index == 0) glDisable(cap); }
GL_EXPORT void glColorMaski(GLuint buf, GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
    if (buf == 0) glColorMask(r, g, b, a);
}
GL_EXPORT void glGenQueries(GLsizei n, GLuint *ids) { for (GLsizei i = 0; i < n; ++i) if (ids) ids[i] = (GLuint)(i + 1); }
GL_EXPORT void glDeleteQueries(GLsizei n, const GLuint *ids) { (void)n; (void)ids; }
GL_EXPORT void glBeginQuery(GLenum target, GLuint id) { (void)target; (void)id; }
GL_EXPORT void glEndQuery(GLenum target) { (void)target; }
GL_EXPORT void glQueryCounter(GLuint id, GLenum target) { (void)id; (void)target; }
GL_EXPORT void glGetQueryObjectiv(GLuint id, GLenum pname, GLint *params) { (void)id; (void)pname; if (params) params[0] = 1; }
GL_EXPORT void glGetQueryObjectui64v(GLuint id, GLenum pname, uint64_t *params) { (void)id; (void)pname; if (params) params[0] = 0; }
GL_EXPORT void glBindAttribLocation(GLuint program, GLuint index, const GLchar *name) { (void)program; (void)index; (void)name; }
GL_EXPORT void glBindFragDataLocation(GLuint program, GLuint color, const GLchar *name) { (void)program; (void)color; (void)name; }
GL_EXPORT void glValidateProgram(GLuint program) { (void)program; }
GL_EXPORT void glClearBufferfv(GLenum buffer, GLint drawbuffer, const GLfloat *value) {
    (void)drawbuffer;
    if (!value) return;
    if (buffer == 0x1800 /* GL_COLOR */) {
        glClearColor(value[0], value[1], value[2], value[3]);
        glClear(0x4000 /* GL_COLOR_BUFFER_BIT */);
    } else if (buffer == 0x1801 /* GL_DEPTH */) {
        glClearDepthf(value[0]);
        glClear(0x0100 /* GL_DEPTH_BUFFER_BIT */);
    }
}
GL_EXPORT void glClearBufferiv(GLenum buffer, GLint drawbuffer, const GLint *value) { (void)buffer; (void)drawbuffer; (void)value; }
GL_EXPORT void glClearBufferuiv(GLenum buffer, GLint drawbuffer, const GLuint *value) { (void)buffer; (void)drawbuffer; (void)value; }
GL_EXPORT void glClearBufferfi(GLenum buffer, GLint drawbuffer, GLfloat depth, GLint stencil) {
    (void)buffer; (void)drawbuffer;
    glClearDepthf(depth);
    glClearStencil(stencil);
    glClear(0x0100 | 0x0400);
}
GL_EXPORT void glDrawArraysInstanced(GLenum mode, GLint first, GLsizei count, GLsizei instancecount) {
    if (instancecount >= 1) glDrawArrays(mode, first, count);
}
GL_EXPORT void glDrawRangeElements(GLenum mode, GLuint start, GLuint end, GLsizei count, GLenum type, const void *indices) {
    (void)start; (void)end;
    glDrawElements(mode, count, type, indices);
}
GL_EXPORT void glTexBuffer(GLenum target, GLenum internalformat, GLuint buffer) { (void)target; (void)internalformat; (void)buffer; }
GL_EXPORT void glUniform1fv(GLint loc, GLsizei count, const GLfloat *v) { if (count >= 1 && v) glUniform1f(loc, v[0]); }
GL_EXPORT void glUniform1iv(GLint loc, GLsizei count, const GLint *v) { if (count >= 1 && v) glUniform1i(loc, v[0]); }
GL_EXPORT void glUniform2i(GLint loc, GLint v0, GLint v1) { glUniform2f(loc, (GLfloat)v0, (GLfloat)v1); }
GL_EXPORT void glUniform3i(GLint loc, GLint v0, GLint v1, GLint v2) { glUniform3f(loc, (GLfloat)v0, (GLfloat)v1, (GLfloat)v2); }
GL_EXPORT void glUniform4i(GLint loc, GLint v0, GLint v1, GLint v2, GLint v3) { glUniform4f(loc, (GLfloat)v0, (GLfloat)v1, (GLfloat)v2, (GLfloat)v3); }
GL_EXPORT void glUniform1ui(GLint loc, GLuint v0) { glUniform1i(loc, (GLint)v0); }
GL_EXPORT void glUniform2ui(GLint loc, GLuint v0, GLuint v1) { glUniform2f(loc, (GLfloat)v0, (GLfloat)v1); }
GL_EXPORT void glUniform3ui(GLint loc, GLuint v0, GLuint v1, GLuint v2) { glUniform3f(loc, (GLfloat)v0, (GLfloat)v1, (GLfloat)v2); }
GL_EXPORT void glUniform4ui(GLint loc, GLuint v0, GLuint v1, GLuint v2, GLuint v3) { glUniform4f(loc, (GLfloat)v0, (GLfloat)v1, (GLfloat)v2, (GLfloat)v3); }
GL_EXPORT void glVertexAttribIPointer(GLuint index, GLint size, GLenum type, GLsizei stride, const void *pointer) {
    glVertexAttribPointer(index, size, type, 0, stride, pointer);
}
GL_EXPORT void glPointSize(GLfloat size) { (void)size; }
GL_EXPORT void glPrimitiveRestartIndex(GLuint index) { (void)index; }
GL_EXPORT void glBlendColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) { (void)r; (void)g; (void)b; (void)a; }
GL_EXPORT void glStencilFuncSeparate(GLenum face, GLenum func, GLint ref, GLuint mask) { (void)face; glStencilFunc(func, ref, mask); }
GL_EXPORT void glStencilMaskSeparate(GLenum face, GLuint mask) { (void)face; glStencilMask(mask); }

// Legacy GL 1.x compatibility no-ops (prevent NULL jumps if fixed-function fallback paths are invoked)
static void gl_noop_v(void) {}
static void gl_noop_1u(GLenum a) { (void)a; }
static void gl_noop_2f(GLfloat a, GLfloat b) { (void)a; (void)b; }
static void gl_noop_3f(GLfloat a, GLfloat b, GLfloat c) { (void)a; (void)b; (void)c; }
static void gl_noop_4f(GLfloat a, GLfloat b, GLfloat c, GLfloat d) { (void)a; (void)b; (void)c; (void)d; }
static void gl_noop_3d(double a, double b, double c) { (void)a; (void)b; (void)c; }
static void gl_noop_4d(double a, double b, double c, double d) { (void)a; (void)b; (void)c; (void)d; }
static void gl_noop_6d(double a, double b, double c, double d, double e, double f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; }
static void gl_noop_p(const void *p) { (void)p; }
static void gl_noop_2u(GLenum a, GLenum b) { (void)a; (void)b; }
static void gl_noop_2u_p(GLenum a, GLenum b, const void *p) { (void)a; (void)b; (void)p; }
static void gl_noop_2u_i(GLenum a, GLenum b, GLint c) { (void)a; (void)b; (void)c; }
static void gl_noop_vp(GLint s, GLenum t, GLsizei st, const void *p) { (void)s; (void)t; (void)st; (void)p; }

GL_EXPORT void *vmia_gles_lookup_proc(const char *name) {
    static const struct { const char *n; void *fn; } procs[] = {
#include "gles_procs_gen.inc"
        {"glPolygonOffsetClamp", (void *)glPolygonOffsetClamp},
        {"glPolygonOffsetClampEXT", (void *)glPolygonOffsetClamp},
        {"glFramebufferTexture", (void *)glFramebufferTexture},
        {"glFramebufferTexture1D", (void *)glFramebufferTexture1D},
        {"glFramebufferTexture1DEXT", (void *)glFramebufferTexture1D},
        {"glFramebufferTexture3D", (void *)glFramebufferTexture3D},
        {"glFramebufferTexture3DEXT", (void *)glFramebufferTexture3D},
        {"glTexImage1D", (void *)glTexImage1D},
        {"glTexSubImage1D", (void *)glTexSubImage1D},
        {"glTexImage3D", (void *)glTexImage3D},
        {"glTexSubImage3D", (void *)glTexSubImage3D},
        {"glTexStorage1D", (void *)glTexStorage1D},
        {"glTexStorage2D", (void *)glTexStorage2D},
        {"glTexStorage3D", (void *)glTexStorage3D},
        {"glTexStorage2DMultisample", (void *)glTexStorage2DMultisample},
        {"glTexStorage3DMultisample", (void *)glTexStorage3DMultisample},
        {"glTexParameteriv", (void *)glTexParameteriv},
        {"glBlitFramebuffer", (void *)glBlitFramebuffer},
        {"glBlitFramebufferEXT", (void *)glBlitFramebuffer},
        {"glFenceSync", (void *)glFenceSync},
        {"glClientWaitSync", (void *)glClientWaitSync},
        {"glWaitSync", (void *)glWaitSync},
        {"glDeleteSync", (void *)glDeleteSync},
        {"glIsSync", (void *)glIsSync},
        {"glDrawElementsBaseVertex", (void *)glDrawElementsBaseVertex},
        {"glDrawElementsInstancedBaseVertex", (void *)glDrawElementsInstancedBaseVertex},
        {"glDrawRangeElementsBaseVertex", (void *)glDrawRangeElementsBaseVertex},
        {"glDrawArraysInstancedBaseInstance", (void *)glDrawArraysInstancedBaseInstance},
        {"glDrawElementsInstancedBaseInstance", (void *)glDrawElementsInstancedBaseInstance},
        {"glGetUniformBlockIndex", (void *)glGetUniformBlockIndex},
        {"glUniformBlockBinding", (void *)glUniformBlockBinding},
        {"glBindBufferRange", (void *)glBindBufferRange},
        {"glBindBufferBase", (void *)glBindBufferBase},
        {"glCopyBufferSubData", (void *)glCopyBufferSubData},
        {"glGetTexImage", (void *)glGetTexImage},
        {"glVertexAttrib4f", (void *)glVertexAttrib4f},
        {"glVertexAttrib4fARB", (void *)glVertexAttrib4f},
        {"glVertexAttrib4fv", (void *)glVertexAttrib4fv},
        {"glVertexAttrib4fvARB", (void *)glVertexAttrib4fv},
        {"glVertexAttrib3f", (void *)glVertexAttrib3f},
        {"glVertexAttrib3fv", (void *)glVertexAttrib3fv},
        {"glVertexAttrib2f", (void *)glVertexAttrib2f},
        {"glVertexAttrib2fv", (void *)glVertexAttrib2fv},
        {"glVertexAttrib1f", (void *)glVertexAttrib1f},
        {"glVertexAttrib1fv", (void *)glVertexAttrib1fv},
        {"glGenSamplers", (void *)glGenSamplers},
        {"glDeleteSamplers", (void *)glDeleteSamplers},
        {"glBindSampler", (void *)glBindSampler},
        {"glSamplerParameteri", (void *)glSamplerParameteri},
        {"glSamplerParameterf", (void *)glSamplerParameterf},
        {"glSamplerParameteriv", (void *)glSamplerParameteriv},
        {"glSamplerParameterfv", (void *)glSamplerParameterfv},
        {"glIsSampler", (void *)glIsSampler},
        {"glMapBuffer", (void *)glMapBuffer},
        {"glMapBufferARB", (void *)glMapBuffer},
        {"glMapBufferRange", (void *)glMapBufferRange},
        {"glFlushMappedBufferRange", (void *)glFlushMappedBufferRange},
        {"glUnmapBuffer", (void *)glUnmapBuffer},
        {"glUnmapBufferARB", (void *)glUnmapBuffer},
        {"glBlendEquationi", (void *)glBlendEquationi},
        {"glBlendEquationiARB", (void *)glBlendEquationi},
        {"glBlendEquationSeparatei", (void *)glBlendEquationSeparatei},
        {"glBlendEquationSeparateiARB", (void *)glBlendEquationSeparatei},
        {"glBlendFunci", (void *)glBlendFunci},
        {"glBlendFunciARB", (void *)glBlendFunci},
        {"glBlendFuncSeparatei", (void *)glBlendFuncSeparatei},
        {"glBlendFuncSeparateiARB", (void *)glBlendFuncSeparatei},
        {"glEnablei", (void *)glEnablei},
        {"glEnableiEXT", (void *)glEnablei},
        {"glEnableiOES", (void *)glEnablei},
        {"glDisablei", (void *)glDisablei},
        {"glDisableiEXT", (void *)glDisablei},
        {"glDisableiOES", (void *)glDisablei},
        {"glColorMaski", (void *)glColorMaski},
        {"glColorMaskiEXT", (void *)glColorMaski},
        {"glColorMaskiOES", (void *)glColorMaski},
        {"glBegin", (void *)gl_noop_1u},
        {"glEnd", (void *)gl_noop_v},
        {"glVertex2f", (void *)gl_noop_2f},
        {"glVertex3f", (void *)gl_noop_3f},
        {"glVertex3fv", (void *)gl_noop_p},
        {"glColor3f", (void *)gl_noop_3f},
        {"glColor3fv", (void *)gl_noop_p},
        {"glColor4f", (void *)gl_noop_4f},
        {"glColor4fv", (void *)gl_noop_p},
        {"glNormal3f", (void *)gl_noop_3f},
        {"glNormal3d", (void *)gl_noop_3d},
        {"glNormal3fv", (void *)gl_noop_p},
        {"glTexCoord2f", (void *)gl_noop_2f},
        {"glTexCoord2fv", (void *)gl_noop_p},
        {"glMatrixMode", (void *)gl_noop_1u},
        {"glLoadIdentity", (void *)gl_noop_v},
        {"glPushMatrix", (void *)gl_noop_v},
        {"glPopMatrix", (void *)gl_noop_v},
        {"glMultMatrixf", (void *)gl_noop_p},
        {"glOrtho", (void *)gl_noop_6d},
        {"glTranslatef", (void *)gl_noop_3f},
        {"glTranslated", (void *)gl_noop_3d},
        {"glRotatef", (void *)gl_noop_4f},
        {"glRotated", (void *)gl_noop_4d},
        {"glScalef", (void *)gl_noop_3f},
        {"glPushAttrib", (void *)gl_noop_1u},
        {"glPopAttrib", (void *)gl_noop_v},
        {"glColorMaterial", (void *)gl_noop_2u},
        {"glLightfv", (void *)gl_noop_2u_p},
        {"glTexEnvi", (void *)gl_noop_2u_i},
        {"glDisableClientState", (void *)gl_noop_1u},
        {"glVertexPointer", (void *)gl_noop_vp},
    };
    for (size_t i = 0; i < sizeof(procs) / sizeof(procs[0]); ++i)
        if (gles_streq(name, procs[i].n)) return procs[i].fn;
    return NULL;
}
