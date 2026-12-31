// Host-independent GLES 3.0 command-stream decoder (host_gles.h; refactor/42-gles.md).

#include "host/gles/host_gles.h"
#include "host/gles/gles_proto.h"

#include "core/linux_errno.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t *host_ids; // indexed by guest_id; 0 means unmapped
    size_t cap;
} GlesNameMap;

static void name_map_free(GlesNameMap *m) {
    free(m->host_ids);
    m->host_ids = NULL;
    m->cap = 0;
}

static int name_map_set(GlesNameMap *m, uint32_t guest_id, uint32_t host_id) {
    if (!guest_id) return 0;
    if (guest_id >= m->cap) {
        size_t next = m->cap ? m->cap * 2 : 64;
        while (next <= guest_id) next *= 2;
        if (next > (1u << 20)) return -LINUX_ENOMEM;
        uint32_t *grown = realloc(m->host_ids, next * sizeof(*grown));
        if (!grown) return -LINUX_ENOMEM;
        memset(grown + m->cap, 0, (next - m->cap) * sizeof(*grown));
        m->host_ids = grown;
        m->cap = next;
    }
    m->host_ids[guest_id] = host_id;
    return 0;
}

static uint32_t name_map_get(const GlesNameMap *m, uint32_t guest_id) {
    if (!guest_id || guest_id >= m->cap) return 0;
    return m->host_ids[guest_id];
}

static uint32_t name_map_take(GlesNameMap *m, uint32_t guest_id) {
    if (!guest_id || guest_id >= m->cap) return 0;
    uint32_t h = m->host_ids[guest_id];
    m->host_ids[guest_id] = 0;
    return h;
}

typedef struct {
    uint32_t id;
    void *backing;
    uint64_t size;
    int in_fallback;
} GlesResource;

typedef struct {
    uint32_t id;
    int is_gles;
    uintptr_t gl_handle;
    uint32_t reply_res_id;
    GlesNameMap buffers, textures, renderbuffers, framebuffers, vaos, programs;
} GlesContext;

struct HostGles {
    HostGlesApi api;
    HostGpu fallback;
    int has_fallback;
    HostGpu gpu;
    GlesContext *contexts;
    size_t context_count, context_cap;
    GlesResource *resources;
    size_t resource_count, resource_cap;
    HostGpuFences fences;
};

static GlesContext *find_context(HostGles *g, uint32_t id) {
    for (size_t i = 0; i < g->context_count; ++i)
        if (g->contexts[i].id == id) return &g->contexts[i];
    return NULL;
}

static GlesResource *find_resource(HostGles *g, uint32_t id) {
    for (size_t i = 0; i < g->resource_count; ++i)
        if (g->resources[i].id == id) return &g->resources[i];
    return NULL;
}

// ---- Little-endian cursor helpers ---------------------------------------------------------------

typedef struct {
    const unsigned char *p;
    size_t len, pos;
} CmdReader;

static int rd_bytes(CmdReader *r, void *out, size_t n) {
    if (n > r->len - r->pos) return -LINUX_EINVAL;
    memcpy(out, r->p + r->pos, n);
    r->pos += n;
    return 0;
}
static int rd_u32(CmdReader *r, uint32_t *out) { return rd_bytes(r, out, 4); }
static int rd_i32(CmdReader *r, int32_t *out) { return rd_bytes(r, out, 4); }
static int rd_f32(CmdReader *r, float *out) { return rd_bytes(r, out, 4); }
static int rd_u64(CmdReader *r, uint64_t *out) { return rd_bytes(r, out, 8); }
static const unsigned char *rd_view(CmdReader *r, size_t n) {
    if (n > r->len - r->pos) return NULL;
    const unsigned char *v = r->p + r->pos;
    r->pos += n;
    return v;
}

static int write_reply(HostGles *g, GlesContext *c, const void *data, size_t len) {
    GlesResource *res = find_resource(g, c->reply_res_id);
    if (!res || !res->backing || len > res->size) return -LINUX_EINVAL;
    memcpy(res->backing, data, len);
    return 0;
}

static int write_reply_u32_bytes(HostGles *g, GlesContext *c, const void *data, uint32_t len) {
    GlesResource *res = find_resource(g, c->reply_res_id);
    if (!res || !res->backing || (uint64_t)len + 4 > res->size) return -LINUX_EINVAL;
    memcpy(res->backing, &len, 4);
    if (len) memcpy((unsigned char *)res->backing + 4, data, len);
    return 0;
}

// ---- Command execution --------------------------------------------------------------------------

static int exec_gen_ids(CmdReader *r, GlesNameMap *map, void *api_ctx,
                        void (*gen_fn)(void *, int32_t, uint32_t *)) {
    uint32_t count = 0;
    if (rd_u32(r, &count) || count > 4096) return -LINUX_EINVAL;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t gid = 0, hid = 0;
        if (rd_u32(r, &gid)) return -LINUX_EINVAL;
        if (gen_fn) gen_fn(api_ctx, 1, &hid);
        int err = name_map_set(map, gid, hid);
        if (err) return err;
    }
    return 0;
}

static int exec_del_ids(CmdReader *r, GlesNameMap *map, void *api_ctx,
                        void (*del_fn)(void *, int32_t, const uint32_t *)) {
    uint32_t count = 0;
    if (rd_u32(r, &count) || count > 4096) return -LINUX_EINVAL;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t gid = 0;
        if (rd_u32(r, &gid)) return -LINUX_EINVAL;
        uint32_t hid = name_map_take(map, gid);
        if (hid && del_fn) del_fn(api_ctx, 1, &hid);
    }
    return 0;
}

static int exec_one(HostGles *g, GlesContext *c, uint32_t op, CmdReader *r) {
    const HostGlesApi *a = &g->api;
    void *actx = a->ctx;
    switch (op) {
    case GLES_OP_SET_REPLY_BLOB: {
        uint32_t res_id = 0;
        if (rd_u32(r, &res_id)) return -LINUX_EINVAL;
        c->reply_res_id = res_id;
        return 0;
    }
    case GLES_OP_GET_STRING: {
        uint32_t name = 0;
        if (rd_u32(r, &name)) return -LINUX_EINVAL;
        const char *s = a->get_string ? a->get_string(actx, name) : "";
        if (!s) s = "";
        uint32_t len = (uint32_t)strlen(s) + 1;
        return write_reply_u32_bytes(g, c, s, len);
    }
    case GLES_OP_GET_ERROR: {
        uint32_t err = a->get_error ? a->get_error(actx) : 0;
        return write_reply(g, c, &err, 4);
    }
    case GLES_OP_GET_INTEGERV: {
        uint32_t pname = 0, max_count = 0;
        if (rd_u32(r, &pname) || rd_u32(r, &max_count) || max_count > 64) return -LINUX_EINVAL;
        int32_t vals[64];
        memset(vals, 0, sizeof(vals));
        if (a->get_integerv && max_count) a->get_integerv(actx, pname, vals);
        return write_reply_u32_bytes(g, c, vals, max_count * 4);
    }
    case GLES_OP_FLUSH:
        if (a->flush) a->flush(actx);
        return 0;
    case GLES_OP_FINISH: {
        if (a->finish) a->finish(actx);
        uint32_t ok = 1;
        return write_reply(g, c, &ok, 4);
    }
    case GLES_OP_VIEWPORT: {
        int32_t x, y, w, h;
        if (rd_i32(r, &x) || rd_i32(r, &y) || rd_i32(r, &w) || rd_i32(r, &h)) return -LINUX_EINVAL;
        if (a->viewport) a->viewport(actx, x, y, w, h);
        return 0;
    }
    case GLES_OP_SCISSOR: {
        int32_t x, y, w, h;
        if (rd_i32(r, &x) || rd_i32(r, &y) || rd_i32(r, &w) || rd_i32(r, &h)) return -LINUX_EINVAL;
        if (a->scissor) a->scissor(actx, x, y, w, h);
        return 0;
    }
    case GLES_OP_ENABLE: {
        uint32_t cap;
        if (rd_u32(r, &cap)) return -LINUX_EINVAL;
        if (a->enable) a->enable(actx, cap);
        return 0;
    }
    case GLES_OP_DISABLE: {
        uint32_t cap;
        if (rd_u32(r, &cap)) return -LINUX_EINVAL;
        if (a->disable) a->disable(actx, cap);
        return 0;
    }
    case GLES_OP_CLEAR_COLOR: {
        float cr, cg, cb, ca;
        if (rd_f32(r, &cr) || rd_f32(r, &cg) || rd_f32(r, &cb) || rd_f32(r, &ca)) return -LINUX_EINVAL;
        if (a->clear_color) a->clear_color(actx, cr, cg, cb, ca);
        return 0;
    }
    case GLES_OP_CLEAR_DEPTHF: {
        float d;
        if (rd_f32(r, &d)) return -LINUX_EINVAL;
        if (a->clear_depthf) a->clear_depthf(actx, d);
        return 0;
    }
    case GLES_OP_CLEAR_STENCIL: {
        int32_t s;
        if (rd_i32(r, &s)) return -LINUX_EINVAL;
        if (a->clear_stencil) a->clear_stencil(actx, s);
        return 0;
    }
    case GLES_OP_CLEAR: {
        uint32_t mask;
        if (rd_u32(r, &mask)) return -LINUX_EINVAL;
        if (a->clear) a->clear(actx, mask);
        return 0;
    }
    case GLES_OP_BLEND_FUNC: {
        uint32_t sf, df;
        if (rd_u32(r, &sf) || rd_u32(r, &df)) return -LINUX_EINVAL;
        if (a->blend_func) a->blend_func(actx, sf, df);
        return 0;
    }
    case GLES_OP_DEPTH_FUNC: {
        uint32_t f;
        if (rd_u32(r, &f)) return -LINUX_EINVAL;
        if (a->depth_func) a->depth_func(actx, f);
        return 0;
    }
    case GLES_OP_CULL_FACE: {
        uint32_t m;
        if (rd_u32(r, &m)) return -LINUX_EINVAL;
        if (a->cull_face) a->cull_face(actx, m);
        return 0;
    }
    case GLES_OP_GEN_RENDERBUFFERS: return exec_gen_ids(r, &c->renderbuffers, actx, a->gen_renderbuffers);
    case GLES_OP_DELETE_RENDERBUFFERS: return exec_del_ids(r, &c->renderbuffers, actx, a->delete_renderbuffers);
    case GLES_OP_BIND_RENDERBUFFER: {
        uint32_t target, gid;
        if (rd_u32(r, &target) || rd_u32(r, &gid)) return -LINUX_EINVAL;
        if (a->bind_renderbuffer) a->bind_renderbuffer(actx, target, name_map_get(&c->renderbuffers, gid));
        return 0;
    }
    case GLES_OP_RENDERBUFFER_STORAGE: {
        uint32_t target, fmt;
        int32_t w, h;
        if (rd_u32(r, &target) || rd_u32(r, &fmt) || rd_i32(r, &w) || rd_i32(r, &h)) return -LINUX_EINVAL;
        if (a->renderbuffer_storage) a->renderbuffer_storage(actx, target, fmt, w, h);
        return 0;
    }
    case GLES_OP_GEN_FRAMEBUFFERS: return exec_gen_ids(r, &c->framebuffers, actx, a->gen_framebuffers);
    case GLES_OP_DELETE_FRAMEBUFFERS: return exec_del_ids(r, &c->framebuffers, actx, a->delete_framebuffers);
    case GLES_OP_BIND_FRAMEBUFFER: {
        uint32_t target, gid;
        if (rd_u32(r, &target) || rd_u32(r, &gid)) return -LINUX_EINVAL;
        if (a->bind_framebuffer) a->bind_framebuffer(actx, target, name_map_get(&c->framebuffers, gid));
        return 0;
    }
    case GLES_OP_FRAMEBUFFER_RENDERBUFFER: {
        uint32_t target, att, rbt, gid;
        if (rd_u32(r, &target) || rd_u32(r, &att) || rd_u32(r, &rbt) || rd_u32(r, &gid)) return -LINUX_EINVAL;
        if (a->framebuffer_renderbuffer)
            a->framebuffer_renderbuffer(actx, target, att, rbt, name_map_get(&c->renderbuffers, gid));
        return 0;
    }
    case GLES_OP_FRAMEBUFFER_TEXTURE_2D: {
        uint32_t target, att, tt, gid;
        int32_t level;
        if (rd_u32(r, &target) || rd_u32(r, &att) || rd_u32(r, &tt) || rd_u32(r, &gid) || rd_i32(r, &level))
            return -LINUX_EINVAL;
        if (a->framebuffer_texture_2d)
            a->framebuffer_texture_2d(actx, target, att, tt, name_map_get(&c->textures, gid), level);
        return 0;
    }
    case GLES_OP_CHECK_FRAMEBUFFER_STATUS: {
        uint32_t target;
        if (rd_u32(r, &target)) return -LINUX_EINVAL;
        uint32_t st = a->check_framebuffer_status ? a->check_framebuffer_status(actx, target) : 0;
        return write_reply(g, c, &st, 4);
    }
    case GLES_OP_CREATE_SHADER: {
        uint32_t type, gid;
        if (rd_u32(r, &type) || rd_u32(r, &gid)) return -LINUX_EINVAL;
        uint32_t hid = a->create_shader ? a->create_shader(actx, type) : 0;
        return name_map_set(&c->programs, gid, hid);
    }
    case GLES_OP_DELETE_SHADER: {
        uint32_t gid;
        if (rd_u32(r, &gid)) return -LINUX_EINVAL;
        // OpenGL defers shader deletion while attached to any program; keep the name mapping
        // so subsequent glCompileShader/glGetShaderiv/glDetachShader calls still resolve.
        uint32_t hid = name_map_get(&c->programs, gid);
        if (hid && a->delete_shader) a->delete_shader(actx, hid);
        return 0;
    }
    case GLES_OP_SHADER_SOURCE: {
        uint32_t gid, slen;
        if (rd_u32(r, &gid) || rd_u32(r, &slen)) return -LINUX_EINVAL;
        const unsigned char *src = rd_view(r, slen);
        if (!src) return -LINUX_EINVAL;
        if (a->shader_source) a->shader_source(actx, name_map_get(&c->programs, gid), (const char *)src, (int32_t)slen);
        return 0;
    }
    case GLES_OP_COMPILE_SHADER: {
        uint32_t gid;
        if (rd_u32(r, &gid)) return -LINUX_EINVAL;
        if (a->compile_shader) a->compile_shader(actx, name_map_get(&c->programs, gid));
        return 0;
    }
    case GLES_OP_GET_SHADERIV: {
        uint32_t gid, pname;
        if (rd_u32(r, &gid) || rd_u32(r, &pname)) return -LINUX_EINVAL;
        int32_t val = 0;
        if (a->get_shaderiv) a->get_shaderiv(actx, name_map_get(&c->programs, gid), pname, &val);
        return write_reply(g, c, &val, 4);
    }
    case GLES_OP_GET_SHADER_INFO_LOG: {
        uint32_t gid, max_len;
        if (rd_u32(r, &gid) || rd_u32(r, &max_len)) return -LINUX_EINVAL;
        if (max_len > 65536) max_len = 65536;
        char *buf = calloc(1, max_len ? max_len : 1);
        if (!buf) return -LINUX_ENOMEM;
        int32_t got = 0;
        if (a->get_shader_info_log && max_len)
            a->get_shader_info_log(actx, name_map_get(&c->programs, gid), (int32_t)max_len, &got, buf);
        if (got < 0) got = 0;
        if ((uint32_t)got >= max_len && max_len) got = (int32_t)max_len - 1;
        buf[got] = 0;
        int err = write_reply_u32_bytes(g, c, buf, (uint32_t)got + 1);
        free(buf);
        return err;
    }
    case GLES_OP_CREATE_PROGRAM: {
        uint32_t gid;
        if (rd_u32(r, &gid)) return -LINUX_EINVAL;
        uint32_t hid = a->create_program ? a->create_program(actx) : 0;
        return name_map_set(&c->programs, gid, hid);
    }
    case GLES_OP_DELETE_PROGRAM: {
        uint32_t gid;
        if (rd_u32(r, &gid)) return -LINUX_EINVAL;
        uint32_t hid = name_map_take(&c->programs, gid);
        if (hid && a->delete_program) a->delete_program(actx, hid);
        return 0;
    }
    case GLES_OP_ATTACH_SHADER: {
        uint32_t pgid, sgid;
        if (rd_u32(r, &pgid) || rd_u32(r, &sgid)) return -LINUX_EINVAL;
        if (a->attach_shader) a->attach_shader(actx, name_map_get(&c->programs, pgid), name_map_get(&c->programs, sgid));
        return 0;
    }
    case GLES_OP_DETACH_SHADER: {
        uint32_t pgid, sgid;
        if (rd_u32(r, &pgid) || rd_u32(r, &sgid)) return -LINUX_EINVAL;
        if (a->detach_shader) a->detach_shader(actx, name_map_get(&c->programs, pgid), name_map_get(&c->programs, sgid));
        return 0;
    }
    case GLES_OP_LINK_PROGRAM: {
        uint32_t pgid;
        if (rd_u32(r, &pgid)) return -LINUX_EINVAL;
        if (a->link_program) a->link_program(actx, name_map_get(&c->programs, pgid));
        return 0;
    }
    case GLES_OP_GET_PROGRAMIV: {
        uint32_t pgid, pname;
        if (rd_u32(r, &pgid) || rd_u32(r, &pname)) return -LINUX_EINVAL;
        int32_t val = 0;
        if (a->get_programiv) a->get_programiv(actx, name_map_get(&c->programs, pgid), pname, &val);
        return write_reply(g, c, &val, 4);
    }
    case GLES_OP_GET_PROGRAM_INFO_LOG: {
        uint32_t pgid, max_len;
        if (rd_u32(r, &pgid) || rd_u32(r, &max_len)) return -LINUX_EINVAL;
        if (max_len > 65536) max_len = 65536;
        char *buf = calloc(1, max_len ? max_len : 1);
        if (!buf) return -LINUX_ENOMEM;
        int32_t got = 0;
        if (a->get_program_info_log && max_len)
            a->get_program_info_log(actx, name_map_get(&c->programs, pgid), (int32_t)max_len, &got, buf);
        if (got < 0) got = 0;
        if ((uint32_t)got >= max_len && max_len) got = (int32_t)max_len - 1;
        buf[got] = 0;
        int err = write_reply_u32_bytes(g, c, buf, (uint32_t)got + 1);
        free(buf);
        return err;
    }
    case GLES_OP_USE_PROGRAM: {
        uint32_t pgid;
        if (rd_u32(r, &pgid)) return -LINUX_EINVAL;
        if (a->use_program) a->use_program(actx, name_map_get(&c->programs, pgid));
        return 0;
    }
    case GLES_OP_GET_UNIFORM_LOCATION: {
        uint32_t pgid, nlen;
        if (rd_u32(r, &pgid) || rd_u32(r, &nlen) || nlen > 1024) return -LINUX_EINVAL;
        const unsigned char *nb = rd_view(r, nlen);
        if (!nb) return -LINUX_EINVAL;
        char name[1025];
        memcpy(name, nb, nlen);
        name[nlen] = 0;
        int32_t loc = a->get_uniform_location ? a->get_uniform_location(actx, name_map_get(&c->programs, pgid), name) : -1;
        return write_reply(g, c, &loc, 4);
    }
    case GLES_OP_GET_ATTRIB_LOCATION: {
        uint32_t pgid, nlen;
        if (rd_u32(r, &pgid) || rd_u32(r, &nlen) || nlen > 1024) return -LINUX_EINVAL;
        const unsigned char *nb = rd_view(r, nlen);
        if (!nb) return -LINUX_EINVAL;
        char name[1025];
        memcpy(name, nb, nlen);
        name[nlen] = 0;
        int32_t loc = a->get_attrib_location ? a->get_attrib_location(actx, name_map_get(&c->programs, pgid), name) : -1;
        return write_reply(g, c, &loc, 4);
    }
    case GLES_OP_UNIFORM1I: {
        int32_t loc, v0;
        if (rd_i32(r, &loc) || rd_i32(r, &v0)) return -LINUX_EINVAL;
        if (a->uniform1i) a->uniform1i(actx, loc, v0);
        return 0;
    }
    case GLES_OP_UNIFORM1F: {
        int32_t loc;
        float v0;
        if (rd_i32(r, &loc) || rd_f32(r, &v0)) return -LINUX_EINVAL;
        if (a->uniform1f) a->uniform1f(actx, loc, v0);
        return 0;
    }
    case GLES_OP_UNIFORM2F: {
        int32_t loc;
        float v0, v1;
        if (rd_i32(r, &loc) || rd_f32(r, &v0) || rd_f32(r, &v1)) return -LINUX_EINVAL;
        if (a->uniform2f) a->uniform2f(actx, loc, v0, v1);
        return 0;
    }
    case GLES_OP_UNIFORM3F: {
        int32_t loc;
        float v0, v1, v2;
        if (rd_i32(r, &loc) || rd_f32(r, &v0) || rd_f32(r, &v1) || rd_f32(r, &v2)) return -LINUX_EINVAL;
        if (a->uniform3f) a->uniform3f(actx, loc, v0, v1, v2);
        return 0;
    }
    case GLES_OP_UNIFORM4F: {
        int32_t loc;
        float v0, v1, v2, v3;
        if (rd_i32(r, &loc) || rd_f32(r, &v0) || rd_f32(r, &v1) || rd_f32(r, &v2) || rd_f32(r, &v3)) return -LINUX_EINVAL;
        if (a->uniform4f) a->uniform4f(actx, loc, v0, v1, v2, v3);
        return 0;
    }
    case GLES_OP_UNIFORM_MATRIX4FV: {
        int32_t loc, count;
        uint32_t transpose;
        if (rd_i32(r, &loc) || rd_i32(r, &count) || rd_u32(r, &transpose) || count < 0 || count > 256)
            return -LINUX_EINVAL;
        const unsigned char *v = rd_view(r, (size_t)count * 16 * sizeof(float));
        if (!v) return -LINUX_EINVAL;
        if (a->uniform_matrix4fv) a->uniform_matrix4fv(actx, loc, count, (uint8_t)(transpose != 0), (const float *)v);
        return 0;
    }
    case GLES_OP_UNIFORM_MATRIX3FV: {
        int32_t loc, count;
        uint32_t transpose;
        if (rd_i32(r, &loc) || rd_i32(r, &count) || rd_u32(r, &transpose) || count < 0 || count > 256)
            return -LINUX_EINVAL;
        const unsigned char *v = rd_view(r, (size_t)count * 9 * sizeof(float));
        if (!v) return -LINUX_EINVAL;
        if (a->uniform_matrix3fv) a->uniform_matrix3fv(actx, loc, count, (uint8_t)(transpose != 0), (const float *)v);
        return 0;
    }
    case GLES_OP_DEPTH_MASK: {
        uint32_t flag;
        if (rd_u32(r, &flag)) return -LINUX_EINVAL;
        if (a->depth_mask) a->depth_mask(actx, (uint8_t)(flag != 0));
        return 0;
    }
    case GLES_OP_COLOR_MASK: {
        uint32_t cr, cg, cb, ca;
        if (rd_u32(r, &cr) || rd_u32(r, &cg) || rd_u32(r, &cb) || rd_u32(r, &ca)) return -LINUX_EINVAL;
        if (a->color_mask) a->color_mask(actx, (uint8_t)(cr != 0), (uint8_t)(cg != 0), (uint8_t)(cb != 0), (uint8_t)(ca != 0));
        return 0;
    }
    case GLES_OP_VERTEX_ATTRIB_DIVISOR: {
        uint32_t idx, div;
        if (rd_u32(r, &idx) || rd_u32(r, &div)) return -LINUX_EINVAL;
        if (a->vertex_attrib_divisor) a->vertex_attrib_divisor(actx, idx, div);
        return 0;
    }
    case GLES_OP_DRAW_ELEMENTS_INSTANCED: {
        uint32_t mode, type;
        int32_t count, primcount;
        uint64_t offset;
        if (rd_u32(r, &mode) || rd_i32(r, &count) || rd_u32(r, &type) || rd_u64(r, &offset) || rd_i32(r, &primcount))
            return -LINUX_EINVAL;
        if (a->draw_elements_instanced) a->draw_elements_instanced(actx, mode, count, type, offset, primcount);
        else if (a->draw_elements && primcount >= 1) a->draw_elements(actx, mode, count, type, offset);
        return 0;
    }
    case GLES_OP_GEN_BUFFERS: return exec_gen_ids(r, &c->buffers, actx, a->gen_buffers);
    case GLES_OP_DELETE_BUFFERS: return exec_del_ids(r, &c->buffers, actx, a->delete_buffers);
    case GLES_OP_BIND_BUFFER: {
        uint32_t target, gid;
        if (rd_u32(r, &target) || rd_u32(r, &gid)) return -LINUX_EINVAL;
        if (a->bind_buffer) a->bind_buffer(actx, target, name_map_get(&c->buffers, gid));
        return 0;
    }
    case GLES_OP_BUFFER_DATA: {
        uint32_t target, size, usage, has_data;
        if (rd_u32(r, &target) || rd_u32(r, &size) || rd_u32(r, &usage) || rd_u32(r, &has_data))
            return -LINUX_EINVAL;
        const void *data = NULL;
        if (has_data) {
            data = rd_view(r, size);
            if (!data) return -LINUX_EINVAL;
        }
        if (a->buffer_data) a->buffer_data(actx, target, (intptr_t)size, data, usage);
        return 0;
    }
    case GLES_OP_BUFFER_SUB_DATA: {
        uint32_t target, offset, size;
        if (rd_u32(r, &target) || rd_u32(r, &offset) || rd_u32(r, &size)) return -LINUX_EINVAL;
        const void *data = rd_view(r, size);
        if (!data) return -LINUX_EINVAL;
        if (a->buffer_sub_data) a->buffer_sub_data(actx, target, (intptr_t)offset, (intptr_t)size, data);
        return 0;
    }
    case GLES_OP_GEN_VERTEX_ARRAYS: return exec_gen_ids(r, &c->vaos, actx, a->gen_vertex_arrays);
    case GLES_OP_DELETE_VERTEX_ARRAYS: return exec_del_ids(r, &c->vaos, actx, a->delete_vertex_arrays);
    case GLES_OP_BIND_VERTEX_ARRAY: {
        uint32_t gid;
        if (rd_u32(r, &gid)) return -LINUX_EINVAL;
        if (a->bind_vertex_array) a->bind_vertex_array(actx, name_map_get(&c->vaos, gid));
        return 0;
    }
    case GLES_OP_ENABLE_VERTEX_ATTRIB_ARRAY: {
        uint32_t idx;
        if (rd_u32(r, &idx)) return -LINUX_EINVAL;
        if (a->enable_vertex_attrib_array) a->enable_vertex_attrib_array(actx, idx);
        return 0;
    }
    case GLES_OP_DISABLE_VERTEX_ATTRIB_ARRAY: {
        uint32_t idx;
        if (rd_u32(r, &idx)) return -LINUX_EINVAL;
        if (a->disable_vertex_attrib_array) a->disable_vertex_attrib_array(actx, idx);
        return 0;
    }
    case GLES_OP_VERTEX_ATTRIB_POINTER: {
        uint32_t idx, type, norm;
        int32_t size, stride;
        uint64_t offset;
        if (rd_u32(r, &idx) || rd_i32(r, &size) || rd_u32(r, &type) || rd_u32(r, &norm) ||
            rd_i32(r, &stride) || rd_u64(r, &offset))
            return -LINUX_EINVAL;
        if (a->vertex_attrib_pointer)
            a->vertex_attrib_pointer(actx, idx, size, type, (uint8_t)(norm != 0), stride, offset);
        return 0;
    }
    case GLES_OP_GEN_TEXTURES: return exec_gen_ids(r, &c->textures, actx, a->gen_textures);
    case GLES_OP_DELETE_TEXTURES: return exec_del_ids(r, &c->textures, actx, a->delete_textures);
    case GLES_OP_BIND_TEXTURE: {
        uint32_t target, gid;
        if (rd_u32(r, &target) || rd_u32(r, &gid)) return -LINUX_EINVAL;
        if (a->bind_texture) a->bind_texture(actx, target, name_map_get(&c->textures, gid));
        return 0;
    }
    case GLES_OP_ACTIVE_TEXTURE: {
        uint32_t tex;
        if (rd_u32(r, &tex)) return -LINUX_EINVAL;
        if (a->active_texture) a->active_texture(actx, tex);
        return 0;
    }
    case GLES_OP_TEX_PARAMETERI: {
        uint32_t target, pname;
        int32_t param;
        if (rd_u32(r, &target) || rd_u32(r, &pname) || rd_i32(r, &param)) return -LINUX_EINVAL;
        if (a->tex_parameteri) a->tex_parameteri(actx, target, pname, param);
        return 0;
    }
    case GLES_OP_TEX_IMAGE_2D: {
        uint32_t target, fmt, type, dlen;
        int32_t level, ifmt, w, h, border;
        if (rd_u32(r, &target) || rd_i32(r, &level) || rd_i32(r, &ifmt) || rd_i32(r, &w) || rd_i32(r, &h) ||
            rd_i32(r, &border) || rd_u32(r, &fmt) || rd_u32(r, &type) || rd_u32(r, &dlen))
            return -LINUX_EINVAL;
        const void *pixels = NULL;
        if (dlen) {
            pixels = rd_view(r, dlen);
            if (!pixels) return -LINUX_EINVAL;
        }
        if (a->tex_image_2d) a->tex_image_2d(actx, target, level, ifmt, w, h, border, fmt, type, pixels);
        return 0;
    }
    case GLES_OP_TEX_SUB_IMAGE_2D: {
        uint32_t target, fmt, type, dlen;
        int32_t level, x, y, w, h;
        if (rd_u32(r, &target) || rd_i32(r, &level) || rd_i32(r, &x) || rd_i32(r, &y) || rd_i32(r, &w) ||
            rd_i32(r, &h) || rd_u32(r, &fmt) || rd_u32(r, &type) || rd_u32(r, &dlen))
            return -LINUX_EINVAL;
        const void *pixels = dlen ? rd_view(r, dlen) : NULL;
        if (dlen && !pixels) return -LINUX_EINVAL;
        if (a->tex_sub_image_2d) a->tex_sub_image_2d(actx, target, level, x, y, w, h, fmt, type, pixels);
        return 0;
    }
    case GLES_OP_DRAW_ARRAYS: {
        uint32_t mode;
        int32_t first, count;
        if (rd_u32(r, &mode) || rd_i32(r, &first) || rd_i32(r, &count)) return -LINUX_EINVAL;
        if (a->draw_arrays) a->draw_arrays(actx, mode, first, count);
        return 0;
    }
    case GLES_OP_DRAW_ELEMENTS: {
        uint32_t mode, type;
        int32_t count;
        uint64_t offset;
        if (rd_u32(r, &mode) || rd_i32(r, &count) || rd_u32(r, &type) || rd_u64(r, &offset)) return -LINUX_EINVAL;
        if (a->draw_elements) a->draw_elements(actx, mode, count, type, offset);
        return 0;
    }
    case GLES_OP_READ_PIXELS: {
        int32_t x, y, w, h;
        uint32_t fmt, type, max_bytes;
        if (rd_i32(r, &x) || rd_i32(r, &y) || rd_i32(r, &w) || rd_i32(r, &h) ||
            rd_u32(r, &fmt) || rd_u32(r, &type) || rd_u32(r, &max_bytes))
            return -LINUX_EINVAL;
        GlesResource *res = find_resource(g, c->reply_res_id);
        if (!res || !res->backing || (uint64_t)max_bytes + 4 > res->size) return -LINUX_EINVAL;
        unsigned char *dst = (unsigned char *)res->backing + 4;
        if (a->read_pixels && w > 0 && h > 0) a->read_pixels(actx, x, y, w, h, fmt, type, dst);
        memcpy(res->backing, &max_bytes, 4);
        return 0;
    }
    case GLES_OP_EXPORT_RENDERBUFFER: {
        uint32_t rb_gid, res_id;
        if (rd_u32(r, &rb_gid) || rd_u32(r, &res_id)) return -LINUX_EINVAL;
        if (a->export_renderbuffer)
            a->export_renderbuffer(actx, name_map_get(&c->renderbuffers, rb_gid), res_id);
        return 0;
    }
    case GLES_OP_VERTEX_ATTRIB_4F: {
        uint32_t index;
        float x, y, z, w;
        if (rd_u32(r, &index) || rd_f32(r, &x) || rd_f32(r, &y) || rd_f32(r, &z) || rd_f32(r, &w))
            return -LINUX_EINVAL;
        if (a->vertex_attrib4f) a->vertex_attrib4f(actx, index, x, y, z, w);
        return 0;
    }
    case GLES_OP_BLIT_FRAMEBUFFER: {
        int32_t sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1;
        uint32_t mask, filter;
        if (rd_i32(r, &sx0) || rd_i32(r, &sy0) || rd_i32(r, &sx1) || rd_i32(r, &sy1) ||
            rd_i32(r, &dx0) || rd_i32(r, &dy0) || rd_i32(r, &dx1) || rd_i32(r, &dy1) ||
            rd_u32(r, &mask) || rd_u32(r, &filter))
            return -LINUX_EINVAL;
        if (a->blit_framebuffer)
            a->blit_framebuffer(actx, sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, mask, filter);
        return 0;
    }
    case GLES_OP_GET_UNIFORM_BLOCK_INDEX: {
        uint32_t pgid, nlen;
        if (rd_u32(r, &pgid) || rd_u32(r, &nlen) || nlen >= 256u) return -LINUX_EINVAL;
        const unsigned char *s = rd_view(r, nlen);
        if (!s) return -LINUX_EINVAL;
        char name[256];
        memcpy(name, s, nlen);
        name[nlen] = 0;
        uint32_t idx = a->get_uniform_block_index
            ? a->get_uniform_block_index(actx, name_map_get(&c->programs, pgid), name)
            : 0xFFFFFFFFu;
        return write_reply(g, c, &idx, 4);
    }
    case GLES_OP_UNIFORM_BLOCK_BINDING: {
        uint32_t pgid, block_idx, binding;
        if (rd_u32(r, &pgid) || rd_u32(r, &block_idx) || rd_u32(r, &binding)) return -LINUX_EINVAL;
        if (a->uniform_block_binding)
            a->uniform_block_binding(actx, name_map_get(&c->programs, pgid), block_idx, binding);
        return 0;
    }
    case GLES_OP_BIND_BUFFER_RANGE: {
        uint32_t target, index, bgid;
        uint64_t offset, size;
        if (rd_u32(r, &target) || rd_u32(r, &index) || rd_u32(r, &bgid) ||
            rd_u64(r, &offset) || rd_u64(r, &size))
            return -LINUX_EINVAL;
        if (a->bind_buffer_range)
            a->bind_buffer_range(actx, target, index, name_map_get(&c->buffers, bgid), offset, size);
        return 0;
    }
    case GLES_OP_COPY_BUFFER_SUB_DATA: {
        uint32_t rt, wt;
        uint64_t ro, wo, sz;
        if (rd_u32(r, &rt) || rd_u32(r, &wt) || rd_u64(r, &ro) || rd_u64(r, &wo) || rd_u64(r, &sz))
            return -LINUX_EINVAL;
        if (a->copy_buffer_sub_data) a->copy_buffer_sub_data(actx, rt, wt, ro, wo, sz);
        return 0;
    }
    default:
        return -LINUX_EINVAL;
    }
}

// ---- HostGpu callbacks --------------------------------------------------------------------------

static int gpu_capset_info(void *ctx, uint32_t index, uint32_t *id, uint32_t *version, uint32_t *size) {
    HostGles *g = ctx;
    uint32_t fb_count = 0;
    if (g->has_fallback) {
        uint32_t fid, fver, fsz;
        while (g->fallback.capset_info(g->fallback.ctx, fb_count, &fid, &fver, &fsz) == 0) {
            if (fb_count == index) {
                *id = fid, *version = fver, *size = fsz;
                return 0;
            }
            ++fb_count;
        }
    }
    if (index == fb_count) {
        *id = HOST_GPU_CAPSET_GLES;
        *version = GLES_PROTO_VERSION;
        *size = 8;
        return 0;
    }
    return -LINUX_EINVAL;
}

static int gpu_capset(void *ctx, uint32_t id, uint32_t version, void *out, uint32_t size) {
    HostGles *g = ctx;
    if (id == HOST_GPU_CAPSET_GLES) {
        if (version > GLES_PROTO_VERSION) return -LINUX_EINVAL;
        uint32_t info[2] = {GLES_PROTO_VERSION, 0};
        size_t n = size < sizeof(info) ? size : sizeof(info);
        memcpy(out, info, n);
        if (size > n) memset((unsigned char *)out + n, 0, size - n);
        return 0;
    }
    if (g->has_fallback) return g->fallback.capset(g->fallback.ctx, id, version, out, size);
    return -LINUX_EINVAL;
}

static int gpu_context_create(void *ctx, uint32_t context, uint32_t capset, const char *name) {
    HostGles *g = ctx;
    if (find_context(g, context)) return 0;
    if (g->context_count == g->context_cap) {
        size_t next = g->context_cap ? g->context_cap * 2 : 8;
        GlesContext *grown = realloc(g->contexts, next * sizeof(*grown));
        if (!grown) return -LINUX_ENOMEM;
        g->contexts = grown;
        g->context_cap = next;
    }
    GlesContext c;
    memset(&c, 0, sizeof(c));
    c.id = context;
    if (capset == HOST_GPU_CAPSET_GLES) {
        c.is_gles = 1;
        if (g->api.context_create) {
            c.gl_handle = g->api.context_create(g->api.ctx, 3, 0, 1);
            if (!c.gl_handle) return -LINUX_EIO;
        }
    } else if (g->has_fallback) {
        int err = g->fallback.context_create(g->fallback.ctx, context, capset, name);
        if (err) return err;
    } else {
        return -LINUX_ENOTSUP;
    }
    g->contexts[g->context_count++] = c;
    return 0;
}

static void gpu_context_destroy(void *ctx, uint32_t context) {
    HostGles *g = ctx;
    for (size_t i = 0; i < g->context_count; ++i) {
        if (g->contexts[i].id != context) continue;
        GlesContext *c = &g->contexts[i];
        if (c->is_gles) {
            if (c->gl_handle && g->api.context_destroy) g->api.context_destroy(g->api.ctx, c->gl_handle);
            name_map_free(&c->buffers);
            name_map_free(&c->textures);
            name_map_free(&c->renderbuffers);
            name_map_free(&c->framebuffers);
            name_map_free(&c->vaos);
            name_map_free(&c->programs);
        } else if (g->has_fallback) {
            g->fallback.context_destroy(g->fallback.ctx, context);
        }
        g->contexts[i] = g->contexts[--g->context_count];
        return;
    }
}

static int resource_room(HostGles *g) {
    if (g->resource_count < g->resource_cap) return 0;
    size_t next = g->resource_cap ? g->resource_cap * 2 : 16;
    GlesResource *grown = realloc(g->resources, next * sizeof(*grown));
    if (!grown) return -LINUX_ENOMEM;
    g->resources = grown;
    g->resource_cap = next;
    return 0;
}

static int gpu_resource_create(void *ctx, uint32_t resource, const HostGpuResource *info, void *backing, uint64_t size) {
    HostGles *g = ctx;
    int error = resource_room(g);
    if (error) return error;
    int in_fb = 0;
    if (g->has_fallback && info && !host_gpu_resource_is_blob(info)) {
        int err = g->fallback.resource_create(g->fallback.ctx, resource, info, backing, size);
        if (err) return err;
        in_fb = 1;
    }
    g->resources[g->resource_count++] = (GlesResource){
        .id = resource, .backing = backing, .size = size, .in_fallback = in_fb,
    };
    return 0;
}

// Only a context of the fallback's makes one: the forwarded commands have none that names a blob.
static int gpu_blob_create(void *ctx, uint32_t context, uint32_t resource, const void *commands, uint32_t commands_size,
                           uint64_t blob, void *backing, uint64_t size) {
    HostGles *g = ctx;
    GlesContext *c = find_context(g, context);
    if (!c || c->is_gles) return -LINUX_EINVAL;
    int error = resource_room(g);
    if (!error)
        error = g->fallback.blob_create(g->fallback.ctx, context, resource, commands, commands_size, blob, backing, size);
    if (error) return error;
    g->resources[g->resource_count++] = (GlesResource){.id = resource, .backing = backing, .size = size, .in_fallback = 1};
    return 0;
}

static void gpu_resource_destroy(void *ctx, uint32_t resource) {
    HostGles *g = ctx;
    for (size_t i = 0; i < g->resource_count; ++i) {
        if (g->resources[i].id != resource) continue;
        if (g->resources[i].in_fallback && g->has_fallback)
            g->fallback.resource_destroy(g->fallback.ctx, resource);
        g->resources[i] = g->resources[--g->resource_count];
        return;
    }
}

static void gpu_context_attach(void *ctx, uint32_t context, uint32_t resource) {
    HostGles *g = ctx;
    GlesContext *c = find_context(g, context);
    GlesResource *r = find_resource(g, resource);
    if (c && !c->is_gles && r && r->in_fallback && g->has_fallback)
        g->fallback.context_attach(g->fallback.ctx, context, resource);
}

static void gpu_context_detach(void *ctx, uint32_t context, uint32_t resource) {
    HostGles *g = ctx;
    GlesContext *c = find_context(g, context);
    GlesResource *r = find_resource(g, resource);
    if (c && !c->is_gles && r && r->in_fallback && g->has_fallback)
        g->fallback.context_detach(g->fallback.ctx, context, resource);
}

static int gpu_transfer(void *ctx, uint32_t context, uint32_t resource, int to_host, uint32_t level,
                        const HostGpuBox *box, uint64_t offset, uint32_t stride, uint32_t layer_stride) {
    HostGles *g = ctx;
    GlesContext *c = find_context(g, context);
    if (c && !c->is_gles && g->has_fallback)
        return g->fallback.transfer(g->fallback.ctx, context, resource, to_host, level, box, offset, stride, layer_stride);
    return 0;
}

static int gpu_submit(void *ctx, uint32_t context, const void *commands, uint32_t size, uint64_t fence) {
    HostGles *g = ctx;
    GlesContext *c = find_context(g, context);
    if (!c) return -LINUX_EINVAL;
    if (!c->is_gles) {
        if (!g->has_fallback) return -LINUX_ENOTSUP;
        int error = g->fallback.submit(g->fallback.ctx, context, commands, size, fence);
        if (!error) g->fences.other = fence;
        return error;
    }
    if (c->gl_handle && g->api.make_current && g->api.make_current(g->api.ctx, c->gl_handle) != 0)
        return -LINUX_EIO;
    const unsigned char *p = commands;
    size_t pos = 0;
    while (pos < size) {
        if (size - pos < GLES_CMD_HEADER_BYTES) return -LINUX_EINVAL;
        uint32_t op = 0, cmd_len = 0;
        memcpy(&op, p + pos, 4);
        memcpy(&cmd_len, p + pos + 4, 4);
        if (cmd_len < GLES_CMD_HEADER_BYTES || cmd_len > size - pos || (cmd_len & 3u))
            return -LINUX_EINVAL;
        CmdReader r = {.p = p + pos + GLES_CMD_HEADER_BYTES, .len = cmd_len - GLES_CMD_HEADER_BYTES, .pos = 0};
        int err = exec_one(g, c, op, &r);
        if (err) return err;
        pos += cmd_len;
    }
    g->fences.own = fence;
    return 0;
}

static uint64_t gpu_retired(void *ctx) {
    HostGles *g = ctx;
    uint64_t own = g->fences.own;
    if (own > 0 && g->api.async_pending && g->api.async_pending(g->api.ctx)) --own;
    return host_gpu_fences_retired(&g->fences, own, g->has_fallback ? g->fallback.retired(g->fallback.ctx) : 0);
}

// The images of the fallback's resources. What the forwarded commands name is their backing alone.

static int64_t gpu_image_size(void *ctx, uint32_t resource, uint32_t level) {
    HostGles *g = ctx;
    const GlesResource *r = find_resource(g, resource);
    if (!r) return -LINUX_EINVAL;
    return r->in_fallback ? g->fallback.image_size(g->fallback.ctx, resource, level) : 0;
}

static int gpu_read(void *ctx, uint32_t resource, uint32_t level, uint32_t layer, void *out, uint64_t size, uint64_t *place) {
    HostGles *g = ctx;
    return g->fallback.read(g->fallback.ctx, resource, level, layer, out, size, place);
}

static int gpu_write(void *ctx, uint32_t resource, uint32_t level, uint32_t layer, const void *bytes, uint64_t size,
                     uint64_t place) {
    HostGles *g = ctx;
    return g->fallback.write(g->fallback.ctx, resource, level, layer, bytes, size, place);
}

static int gpu_context_failed(void *ctx, uint32_t context) {
    HostGles *g = ctx;
    const GlesContext *c = find_context(g, context);
    return !c || (!c->is_gles && g->fallback.context_failed(g->fallback.ctx, context));
}

HostGles *host_gles_new(const HostGlesApi *api, const HostGpu *fallback) {
    if (!api) return NULL;
    HostGles *g = calloc(1, sizeof(*g));
    if (!g) return NULL;
    g->api = *api;
    if (fallback) {
        g->fallback = *fallback;
        g->has_fallback = 1;
    }
    g->gpu = (HostGpu){
        .ctx = g,
        .capset_info = gpu_capset_info,
        .capset = gpu_capset,
        .context_create = gpu_context_create,
        .context_destroy = gpu_context_destroy,
        .resource_create = gpu_resource_create,
        .blob_create = fallback && fallback->blob_create ? gpu_blob_create : NULL,
        .resource_destroy = gpu_resource_destroy,
        .context_attach = gpu_context_attach,
        .context_detach = gpu_context_detach,
        .transfer = gpu_transfer,
        .submit = gpu_submit,
        .retired = gpu_retired,
    };
    if (fallback && fallback->read) {
        g->gpu.image_size = gpu_image_size, g->gpu.read = gpu_read, g->gpu.write = gpu_write;
        g->gpu.context_failed = gpu_context_failed;
    }
    return g;
}

void host_gles_free(HostGles *g) {
    if (!g) return;
    while (g->context_count) gpu_context_destroy(g, g->contexts[g->context_count - 1].id);
    while (g->resource_count) gpu_resource_destroy(g, g->resources[g->resource_count - 1].id);
    free(g->contexts);
    free(g->resources);
    free(g);
}

const HostGpu *host_gles_gpu(HostGles *g) { return g ? &g->gpu : NULL; }

// ---- Snapshot Serialization (display.gpu) -------------------------------------------------------

enum { HOST_GLES_SNAP_V2_MAGIC = 0x32564C47u }; // 'GLV2': live object maps + backend state blob

static size_t name_map_saved_size(const GlesNameMap *m) {
    size_t n = 0;
    for (size_t i = 1; i < m->cap; ++i) if (m->host_ids[i]) ++n;
    return 4u + n * 8u;
}

static size_t name_map_write(const GlesNameMap *m, uint8_t *dst) {
    uint32_t n = 0;
    for (size_t i = 1; i < m->cap; ++i) if (m->host_ids[i]) ++n;
    memcpy(dst, &n, 4);
    size_t pos = 4;
    for (size_t i = 1; i < m->cap; ++i) {
        if (!m->host_ids[i]) continue;
        uint32_t gid = (uint32_t)i, hid = m->host_ids[i];
        memcpy(dst + pos, &gid, 4); pos += 4;
        memcpy(dst + pos, &hid, 4); pos += 4;
    }
    return pos;
}

static int name_map_read(GlesNameMap *m, const uint8_t *buf, size_t len, size_t *pos) {
    if (len - *pos < 4) return -LINUX_EINVAL;
    uint32_t n = 0;
    memcpy(&n, buf + *pos, 4); *pos += 4;
    if (n > (1u << 20) || (size_t)n * 8u > len - *pos) return -LINUX_EINVAL;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t gid = 0, hid = 0;
        memcpy(&gid, buf + *pos, 4); *pos += 4;
        memcpy(&hid, buf + *pos, 4); *pos += 4;
        int err = name_map_set(m, gid, hid);
        if (err) return err;
    }
    return 0;
}

static int live_gles_contexts(const HostGles *g) {
    for (size_t i = 0; i < g->context_count; ++i)
        if (g->contexts[i].is_gles) return 1;
    return 0;
}

int host_gles_snapshot_save(HostGles *g, uint8_t **out_buf, size_t *out_len) {
    if (!g || !out_buf || !out_len) return -LINUX_EINVAL;
    *out_buf = NULL;
    *out_len = 0;
    uint8_t *be_buf = NULL;
    size_t be_len = 0;
    // An instance that never opened a GLES context has nothing of the backend's to save, so it can be
    // saved whatever the backend can do (a browser with WebGL2 only).
    if (live_gles_contexts(g)) {
        if (!g->api.snapshot_save || !g->api.snapshot_restore) return -LINUX_ENOTSUP;
        int err = g->api.snapshot_save(g->api.ctx, &be_buf, &be_len);
        if (err) return err;
    }
    uint32_t n = 0;
    size_t total = 8u + 4u + be_len; // magic(4) + n_ctx(4) + ... + be_len(4) + be_buf
    for (size_t i = 0; i < g->context_count; ++i) {
        const GlesContext *c = &g->contexts[i];
        if (!c->is_gles) continue;
        ++n;
        total += 8u + name_map_saved_size(&c->buffers) + name_map_saved_size(&c->textures) +
                 name_map_saved_size(&c->renderbuffers) + name_map_saved_size(&c->framebuffers) +
                 name_map_saved_size(&c->vaos) + name_map_saved_size(&c->programs);
    }
    uint8_t *buf = malloc(total);
    if (!buf) { free(be_buf); return -LINUX_ENOMEM; }
    size_t pos = 0;
    uint32_t magic = HOST_GLES_SNAP_V2_MAGIC;
    memcpy(buf + pos, &magic, 4); pos += 4;
    memcpy(buf + pos, &n, 4); pos += 4;
    for (size_t i = 0; i < g->context_count; ++i) {
        const GlesContext *c = &g->contexts[i];
        if (!c->is_gles) continue;
        memcpy(buf + pos, &c->id, 4); pos += 4;
        memcpy(buf + pos, &c->reply_res_id, 4); pos += 4;
        pos += name_map_write(&c->buffers, buf + pos);
        pos += name_map_write(&c->textures, buf + pos);
        pos += name_map_write(&c->renderbuffers, buf + pos);
        pos += name_map_write(&c->framebuffers, buf + pos);
        pos += name_map_write(&c->vaos, buf + pos);
        pos += name_map_write(&c->programs, buf + pos);
    }
    uint32_t be_len32 = (uint32_t)be_len;
    memcpy(buf + pos, &be_len32, 4); pos += 4;
    if (be_len) { memcpy(buf + pos, be_buf, be_len); pos += be_len; }
    free(be_buf);
    *out_buf = buf;
    *out_len = pos;
    return 0;
}

int host_gles_snapshot_restore(HostGles *g, const uint8_t *buf, size_t len) {
    if (!g || (!buf && len)) return -LINUX_EINVAL;
    if (len < 4) return -LINUX_EINVAL;
    size_t pos = 0;
    uint32_t magic = 0;
    memcpy(&magic, buf + pos, 4); pos += 4;
    if (magic != HOST_GLES_SNAP_V2_MAGIC) return -LINUX_EINVAL;
    if (len - pos < 4) return -LINUX_EINVAL;
    uint32_t n = 0;
    memcpy(&n, buf + pos, 4); pos += 4;
    if (n > 1024) return -LINUX_EINVAL;
    for (uint32_t i = 0; i < n; ++i) {
        if (len - pos < 8) return -LINUX_EINVAL;
        uint32_t cid = 0, reply_res_id = 0;
        memcpy(&cid, buf + pos, 4); pos += 4;
        memcpy(&reply_res_id, buf + pos, 4); pos += 4;
        int err = gpu_context_create(g, cid, HOST_GPU_CAPSET_GLES, "gles-restore");
        if (err) return err;
        GlesContext *c = find_context(g, cid);
        if (!c || !c->is_gles) return -LINUX_EINVAL;
        c->reply_res_id = reply_res_id;
        if ((err = name_map_read(&c->buffers, buf, len, &pos)) ||
            (err = name_map_read(&c->textures, buf, len, &pos)) ||
            (err = name_map_read(&c->renderbuffers, buf, len, &pos)) ||
            (err = name_map_read(&c->framebuffers, buf, len, &pos)) ||
            (err = name_map_read(&c->vaos, buf, len, &pos)) ||
            (err = name_map_read(&c->programs, buf, len, &pos)))
            return err;
    }
    if (len - pos < 4) return -LINUX_EINVAL;
    uint32_t be_len = 0;
    memcpy(&be_len, buf + pos, 4); pos += 4;
    if (be_len > len - pos) return -LINUX_EINVAL;
    if (!n && !be_len) return 0; // saved without a live context
    if (!g->api.snapshot_restore) return -LINUX_ENOTSUP;
    return g->api.snapshot_restore(g->api.ctx, buf + pos, be_len);
}
