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
    uint32_t reply_bo;
    uint32_t reply_res;
    unsigned char *reply;
    unsigned char *cmd;
    size_t cmd_len;
    uint32_t next_id;
    char str_vendor[128];
    char str_renderer[256];
    char str_version[128];
    char str_glsl[128];
    char str_ext[2048];
    int has_vendor, has_renderer, has_version, has_glsl, has_ext;
};

static struct {
    long tid;
    VmiaGlesCtx *ctx;
} thread_slots[MAX_THREADS];

static VmiaGlesCtx *current_ctx(void) {
    long tid = sys_gettid();
    for (int i = 0; i < MAX_THREADS; ++i)
        if (thread_slots[i].tid == tid) return thread_slots[i].ctx;
    return NULL;
}

static void set_current_ctx(VmiaGlesCtx *ctx) {
    long tid = sys_gettid();
    int empty = -1;
    for (int i = 0; i < MAX_THREADS; ++i) {
        if (thread_slots[i].tid == tid) {
            thread_slots[i].ctx = ctx;
            if (!ctx) thread_slots[i].tid = 0;
            return;
        }
        if (empty < 0 && thread_slots[i].tid == 0) empty = i;
    }
    if (ctx && empty >= 0) {
        thread_slots[empty].tid = tid;
        thread_slots[empty].ctx = ctx;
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

static unsigned char *begin_cmd(VmiaGlesCtx *c, uint32_t op, size_t payload_bytes) {
    size_t aligned = (payload_bytes + 3u) & ~(size_t)3u;
    size_t total = GLES_CMD_HEADER_BYTES + aligned;
    if (total > CMD_BUF_CAP) return NULL;
    if (c->cmd_len + total > CMD_BUF_CAP) {
        if (submit_cmds(c, 0) < 0) return NULL;
    }
    unsigned char *dst = c->cmd + c->cmd_len;
    uint32_t t32 = (uint32_t)total;
    gles_memcpy(dst, &op, 4);
    gles_memcpy(dst + 4, &t32, 4);
    if (aligned > payload_bytes) gles_memset(dst + 8 + payload_bytes, 0, aligned - payload_bytes);
    c->cmd_len += total;
    return dst + 8;
}

static void put_u32(unsigned char *p, size_t off, uint32_t v) { gles_memcpy(p + off, &v, 4); }
static void put_i32(unsigned char *p, size_t off, int32_t v) { gles_memcpy(p + off, &v, 4); }
static void put_f32(unsigned char *p, size_t off, float v) { gles_memcpy(p + off, &v, 4); }
static void put_u64(unsigned char *p, size_t off, uint64_t v) { gles_memcpy(p + off, &v, 8); }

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

    unsigned char *p = begin_cmd(c, GLES_OP_SET_REPLY_BLOB, 4);
    if (p) put_u32(p, 0, c->reply_res);
    submit_cmds(c, 0);
    return c;
}

GL_EXPORT void vmia_gles_ctx_flush(VmiaGlesCtx *c) {
    if (c) submit_cmds(c, 0);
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
    if (!begin_cmd(c, GLES_OP_GET_ERROR, 0) || submit_cmds(c, 1) < 0) return 0x0502;
    uint32_t err = 0;
    gles_memcpy(&err, c->reply, 4);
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

GL_EXPORT void glGenBuffers(GLsizei n, GLuint *names) { gen_objects(GLES_OP_GEN_BUFFERS, n, names); }
GL_EXPORT void glDeleteBuffers(GLsizei n, const GLuint *names) { delete_objects(GLES_OP_DELETE_BUFFERS, n, names); }
GL_EXPORT void glBindBuffer(GLenum target, GLuint name) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    unsigned char *p = begin_cmd(c, GLES_OP_BIND_BUFFER, 8);
    if (p) put_u32(p, 0, target), put_u32(p, 4, name);
}
GL_EXPORT void glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || size < 0) return;
    size_t dlen = data ? (size_t)size : 0;
    unsigned char *p = begin_cmd(c, GLES_OP_BUFFER_DATA, 16 + dlen);
    if (!p) return;
    put_u32(p, 0, target), put_u32(p, 4, (uint32_t)size), put_u32(p, 8, usage), put_u32(p, 12, data ? 1u : 0u);
    if (dlen) gles_memcpy(p + 16, data, dlen);
}
GL_EXPORT void glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const void *data) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || offset < 0 || size <= 0 || !data) return;
    unsigned char *p = begin_cmd(c, GLES_OP_BUFFER_SUB_DATA, 12 + (size_t)size);
    if (!p) return;
    put_u32(p, 0, target), put_u32(p, 4, (uint32_t)offset), put_u32(p, 8, (uint32_t)size);
    gles_memcpy(p + 12, data, (size_t)size);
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
    size_t comps = (fmt == 0x1908 /* RGBA */) ? 4 : (fmt == 0x1907 /* RGB */) ? 3 : 1;
    size_t bpc = (type == 0x1406 /* FLOAT */) ? 4 : (type == 0x1403 /* USHORT */) ? 2 : 1;
    return (size_t)w * (size_t)h * comps * bpc;
}

GL_EXPORT void glTexImage2D(GLenum target, GLint level, GLint ifmt, GLsizei w, GLsizei h, GLint border,
                            GLenum fmt, GLenum type, const void *pixels) {
    VmiaGlesCtx *c = current_ctx();
    if (!c) return;
    size_t dlen = pixels ? pixel_bytes(fmt, type, w, h) : 0;
    unsigned char *p = begin_cmd(c, GLES_OP_TEX_IMAGE_2D, 36 + dlen);
    if (!p) return;
    put_u32(p, 0, target), put_i32(p, 4, level), put_i32(p, 8, ifmt), put_i32(p, 12, w), put_i32(p, 16, h);
    put_i32(p, 20, border), put_u32(p, 24, fmt), put_u32(p, 28, type), put_u32(p, 32, (uint32_t)dlen);
    if (dlen) gles_memcpy(p + 36, pixels, dlen);
}

GL_EXPORT void glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h,
                               GLenum fmt, GLenum type, const void *pixels) {
    VmiaGlesCtx *c = current_ctx();
    if (!c || !pixels) return;
    size_t dlen = pixel_bytes(fmt, type, w, h);
    unsigned char *p = begin_cmd(c, GLES_OP_TEX_SUB_IMAGE_2D, 36 + dlen);
    if (!p) return;
    put_u32(p, 0, target), put_i32(p, 4, level), put_i32(p, 8, x), put_i32(p, 12, y), put_i32(p, 16, w);
    put_i32(p, 20, h), put_u32(p, 24, fmt), put_u32(p, 28, type), put_u32(p, 32, (uint32_t)dlen);
    if (dlen) gles_memcpy(p + 36, pixels, dlen);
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

GL_EXPORT void *vmia_gles_lookup_proc(const char *name) {
    static const struct { const char *n; void *fn; } procs[] = {
        {"glGetString", (void *)glGetString},
        {"glGetError", (void *)glGetError},
        {"glGetIntegerv", (void *)glGetIntegerv},
        {"glFlush", (void *)glFlush},
        {"glFinish", (void *)glFinish},
        {"glViewport", (void *)glViewport},
        {"glClearColor", (void *)glClearColor},
        {"glClear", (void *)glClear},
        {"glGenRenderbuffers", (void *)glGenRenderbuffers},
        {"glBindRenderbuffer", (void *)glBindRenderbuffer},
        {"glRenderbufferStorage", (void *)glRenderbufferStorage},
        {"glGenFramebuffers", (void *)glGenFramebuffers},
        {"glBindFramebuffer", (void *)glBindFramebuffer},
        {"glFramebufferRenderbuffer", (void *)glFramebufferRenderbuffer},
        {"glCheckFramebufferStatus", (void *)glCheckFramebufferStatus},
        {"glCreateShader", (void *)glCreateShader},
        {"glShaderSource", (void *)glShaderSource},
        {"glCompileShader", (void *)glCompileShader},
        {"glGetShaderiv", (void *)glGetShaderiv},
        {"glGetShaderInfoLog", (void *)glGetShaderInfoLog},
        {"glCreateProgram", (void *)glCreateProgram},
        {"glAttachShader", (void *)glAttachShader},
        {"glLinkProgram", (void *)glLinkProgram},
        {"glGetProgramiv", (void *)glGetProgramiv},
        {"glUseProgram", (void *)glUseProgram},
        {"glGenBuffers", (void *)glGenBuffers},
        {"glBindBuffer", (void *)glBindBuffer},
        {"glBufferData", (void *)glBufferData},
        {"glGenVertexArrays", (void *)glGenVertexArrays},
        {"glBindVertexArray", (void *)glBindVertexArray},
        {"glEnableVertexAttribArray", (void *)glEnableVertexAttribArray},
        {"glVertexAttribPointer", (void *)glVertexAttribPointer},
        {"glDrawArrays", (void *)glDrawArrays},
        {"glReadPixels", (void *)glReadPixels},
    };
    for (size_t i = 0; i < sizeof(procs) / sizeof(procs[0]); ++i)
        if (gles_streq(name, procs[i].n)) return procs[i].fn;
    return NULL;
}
