#include "gpu.h"
#include "core/linux_errno.h"
#include "core/snapshot/format.h"
#include "core/snapshot/lazy.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int gpu_materialize_object(KernelGpuContext *ctx, uint32_t handle, const KernelGpuResolveOps *resolve);

static void gpu_obj_clear(KernelGpuObject *obj) {
    if (!obj) return;
    free(obj->desc_data);
    free(obj->pixel_data);
    *obj = (KernelGpuObject){0};
}

static void gpu_save_desc(KernelGpuContext *ctx, uint32_t h, uint32_t flags,
                          uint64_t p0, uint64_t p1, uint64_t p2,
                          const void *desc, size_t desc_size) {
    if (!ctx || !ctx->objects || h == 0 || h >= ctx->capacity) return;
    KernelGpuObject *obj = &ctx->objects[h];
    obj->flags = flags;
    obj->param0 = p0;
    obj->param1 = p1;
    obj->param2 = p2;
    if (desc && desc_size > 0 && desc_size <= (64u << 20)) {
        void *copy = malloc(desc_size);
        if (copy) {
            memcpy(copy, desc, desc_size);
            obj->desc_data = copy;
            obj->desc_size = (uint32_t)desc_size;
        }
    }
}

void kernel_gpu_context_init(KernelGpuContext *ctx, const KernelGpuBackend *backend) {
    if (!ctx) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->backend = backend;
    ctx->next_fence = 1;
    if (backend && backend->context_create) ctx->backend_ctx = backend->context_create();
}

void kernel_gpu_flush(KernelGpuContext *ctx) {
    if (!ctx || !ctx->backend || !ctx->backend->wait_fence || !ctx->backend_ctx) return;
    uint64_t fence = __atomic_load_n(&ctx->last_submitted_fence, __ATOMIC_ACQUIRE);
    if (fence) (void)ctx->backend->wait_fence(ctx->backend_ctx, fence);
}

void kernel_gpu_context_destroy(KernelGpuContext *ctx) {
    if (!ctx) return;
    if (ctx->backend && ctx->backend->wait_fence && ctx->backend_ctx && ctx->next_fence > 1)
        ctx->backend->wait_fence(ctx->backend_ctx, ctx->next_fence - 1);
    if (ctx->objects) {
        for (uint32_t i = 1; i < ctx->capacity; ++i) {
            if (ctx->objects[i].kind != VMIA_GPU_OBJ_NONE) {
                if (ctx->objects[i].backend_obj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                    ctx->backend->object_destroy(ctx->backend_ctx, ctx->objects[i].kind, ctx->objects[i].backend_obj);
                gpu_obj_clear(&ctx->objects[i]);
            }
        }
        free(ctx->objects);
        ctx->objects = NULL;
        ctx->capacity = 0;
    }
    if (ctx->backend && ctx->backend->context_destroy && ctx->backend_ctx) {
        ctx->backend->context_destroy(ctx->backend_ctx);
        ctx->backend_ctx = NULL;
    }
    free(ctx->trace);
    ctx->trace = NULL;
    ctx->backend = NULL;
}

const char *kernel_gpu_op_name(uint32_t op) {
    switch (op) {
    case VMIA_GPU_OP_GET_CAPS: return "GET_CAPS";
    case VMIA_GPU_OP_CREATE_BUFFER: return "CREATE_BUFFER";
    case VMIA_GPU_OP_DESTROY_OBJECT: return "DESTROY_OBJECT";
    case VMIA_GPU_OP_CREATE_TEXTURE: return "CREATE_TEXTURE";
    case VMIA_GPU_OP_CREATE_LIBRARY: return "CREATE_LIBRARY";
    case VMIA_GPU_OP_CREATE_RENDER_PIPELINE: return "CREATE_RENDER_PSO";
    case VMIA_GPU_OP_CREATE_COMPUTE_PIPELINE: return "CREATE_COMPUTE_PSO";
    case VMIA_GPU_OP_CREATE_SAMPLER: return "CREATE_SAMPLER";
    case VMIA_GPU_OP_CREATE_DEPTH_STENCIL: return "CREATE_DS";
    case VMIA_GPU_OP_SUBMIT: return "SUBMIT";
    case VMIA_GPU_OP_WAIT_FENCE: return "WAIT_FENCE";
    case VMIA_GPU_OP_GET_FUNCTION_TYPE: return "GET_FUNC_TYPE";
    case VMIA_GPU_OP_CREATE_FUNCTION: return "CREATE_FUNCTION";
    case VMIA_GPU_OP_UPLOAD_TEXTURE: return "UPLOAD_TEXTURE";
    case VMIA_GPU_OP_CREATE_FENCE: return "CREATE_FENCE";
    case VMIA_GPU_OP_READ_TEXTURE: return "READ_TEXTURE";
    case VMIA_GPU_OP_CREATE_TILE_PIPELINE: return "CREATE_TILE_PSO";
    case VMIA_GPU_OP_CREATE_EVENT: return "CREATE_EVENT";
    case VMIA_GPU_OP_EVENT_OP: return "EVENT_OP";
    case VMIA_GPU_OP_GET_LIBRARY_FUNCTIONS: return "GET_LIB_FUNCS";
    case VMIA_GPU_OP_CREATE_VISIBLE_FUNC_TABLE: return "CREATE_VFT";
    case VMIA_GPU_OP_GET_FUNC_HANDLE: return "GET_FUNC_HANDLE";
    case VMIA_GPU_OP_SET_VISIBLE_FUNC: return "SET_VISIBLE_FUNC";
    case VMIA_GPU_OP_CREATE_ICB: return "CREATE_ICB";
    case VMIA_GPU_OP_CREATE_STITCHED_LIBRARY: return "CREATE_STITCHED_LIB";
    case VMIA_GPU_OP_GET_ARGBUF_LAYOUT: return "GET_ARGBUF_LAYOUT";
    case VMIA_GPU_OP_GET_FUNC_REFLECTION: return "GET_FUNC_REFL";
    default: return "UNKNOWN";
    }
}

size_t kernel_gpu_trace_format(const KernelGpuContext *ctx, uint64_t now_ns, char *buf, size_t cap,
                               size_t max_entries) {
    if (!ctx || !ctx->trace || !buf || cap < 2) return 0;
    const KernelGpuTraceRing *ring = ctx->trace;
    uint64_t head = atomic_load_explicit(&ring->head, memory_order_relaxed);
    uint64_t total = atomic_load_explicit(&ring->total_ops, memory_order_relaxed);
    uint64_t submits = atomic_load_explicit(&ring->total_submits, memory_order_relaxed);
    uint64_t errors = atomic_load_explicit(&ring->total_errors, memory_order_relaxed);
    uint32_t active = 0;
    if (ctx->objects) {
        for (uint32_t i = 1; i < ctx->capacity; ++i)
            if (ctx->objects[i].kind != VMIA_GPU_OBJ_NONE) ++active;
    }
    size_t pos = 0;
    int n = snprintf(buf + pos, cap - pos,
                     "  GPU backend=%s ops=%llu submits=%llu errors=%llu active_objs=%u next_fence=%llu\n",
                     ctx->backend && ctx->backend->name ? ctx->backend->name : "none",
                     (unsigned long long)total, (unsigned long long)submits,
                     (unsigned long long)errors, active, (unsigned long long)ctx->next_fence);
    if (n > 0) pos += (size_t)n < cap - pos ? (size_t)n : cap - pos - 1;
    uint64_t count = head < VMIA_GPU_TRACE_RING_SIZE ? head : VMIA_GPU_TRACE_RING_SIZE;
    if (max_entries && count > max_entries) count = max_entries;
    uint64_t start = head - count;
    for (uint64_t seq = start; seq < head && pos + 1 < cap; ++seq) {
        const VmiaGpuTraceEntry *e = &ring->entries[seq & (VMIA_GPU_TRACE_RING_SIZE - 1)];
        if (e->status == 1) {
            uint64_t ms = (now_ns > e->ts_ns && e->ts_ns) ? (now_ns - e->ts_ns) / 1000000ULL : 0;
            n = snprintf(buf + pos, cap - pos,
                         "    GPU[%lld] IN-FLIGHT %llums %s(%u) arg0=%#llx arg1=%#llx\n",
                         (long long)(seq - head), (unsigned long long)ms,
                         kernel_gpu_op_name(e->op), e->op,
                         (unsigned long long)e->arg0, (unsigned long long)e->arg1);
        } else {
            n = snprintf(buf + pos, cap - pos,
                         "    GPU[%lld] %s(%u) h=%u arg0=%#llx arg1=%#llx -> %d (%uus)\n",
                         (long long)(seq - head),
                         kernel_gpu_op_name(e->op), e->op, e->handle,
                         (unsigned long long)e->arg0, (unsigned long long)e->arg1,
                         e->status, e->dur_us);
        }
        if (n > 0) pos += (size_t)n < cap - pos ? (size_t)n : cap - pos - 1;
    }
    return pos;
}

void *kernel_gpu_lookup(const KernelGpuContext *ctx, uint32_t handle, uint32_t expected_kind) {
    if (!ctx || !ctx->objects || handle == 0 || handle >= ctx->capacity) return NULL;
    KernelGpuObject *obj = &ctx->objects[handle];
    if (obj->kind != expected_kind) return NULL;
    if (!obj->backend_obj && ctx->backend && ctx->backend_ctx)
        (void)gpu_materialize_object((KernelGpuContext *)ctx, handle, NULL);
    return obj->backend_obj;
}

static int gpu_grow_objects(KernelGpuContext *ctx, uint32_t min_cap) {
    if (!ctx) return -1;
    uint32_t new_cap = ctx->capacity ? ctx->capacity : VMIA_GPU_INIT_HANDLES;
    while (new_cap < min_cap && new_cap < VMIA_GPU_MAX_HANDLES) {
        new_cap = (new_cap <= VMIA_GPU_MAX_HANDLES / 2u) ? (new_cap * 2u) : VMIA_GPU_MAX_HANDLES;
    }
    if (new_cap < min_cap || new_cap > VMIA_GPU_MAX_HANDLES) return -1;
    if (new_cap <= ctx->capacity && ctx->objects) return 0;
    KernelGpuObject *grown = realloc(ctx->objects, (size_t)new_cap * sizeof(KernelGpuObject));
    if (!grown) return -1;
    memset(grown + ctx->capacity, 0, (size_t)(new_cap - ctx->capacity) * sizeof(KernelGpuObject));
    ctx->objects = grown;
    ctx->capacity = new_cap;
    return 0;
}

static uint32_t alloc_handle(KernelGpuContext *ctx, uint32_t kind, uint64_t size, void *backend_obj) {
    if (!ctx->objects) {
        if (gpu_grow_objects(ctx, VMIA_GPU_INIT_HANDLES) != 0) return 0;
        ctx->next_handle = 1;
    }
    uint32_t start = ctx->next_handle;
    if (start == 0 || start >= ctx->capacity) start = 1;
    for (uint32_t n = 0; n < ctx->capacity - 1; ++n) {
        uint32_t i = start + n;
        if (i >= ctx->capacity) i -= (ctx->capacity - 1);
        if (ctx->objects[i].kind == VMIA_GPU_OBJ_NONE) {
            ctx->objects[i] = (KernelGpuObject){
                .kind = kind,
                .size = size,
                .backend_obj = backend_obj,
            };
            ctx->next_handle = (i + 1 < ctx->capacity) ? (i + 1) : 1;
            return i;
        }
    }
    if (ctx->capacity < VMIA_GPU_MAX_HANDLES) {
        uint32_t old_cap = ctx->capacity;
        if (gpu_grow_objects(ctx, old_cap + 1u) == 0) {
            ctx->objects[old_cap] = (KernelGpuObject){
                .kind = kind,
                .size = size,
                .backend_obj = backend_obj,
            };
            ctx->next_handle = (old_cap + 1 < ctx->capacity) ? (old_cap + 1) : 1;
            return old_cap;
        }
    }
    return 0;
}

static int gpu_pixel_format_compressed_block(uint32_t fmt, uint32_t *out_bw, uint32_t *out_bh, uint32_t *out_bb) {
    uint32_t bw = 4u, bh = 4u, bb = 16u;
    switch (fmt) {
    case 130u: case 131u: case 140u: case 141u:
    case 170u: case 172u: case 180u: case 181u: case 182u: case 183u:
        bb = 8u; break;
    case 132u: case 133u: case 134u: case 135u:
    case 142u: case 143u: case 150u: case 151u: case 152u: case 153u:
    case 174u: case 176u: case 178u: case 179u:
        bb = 16u; break;
    case 186u: case 204u: bw = 4u; bh = 4u; break;
    case 187u: case 205u: bw = 5u; bh = 4u; break;
    case 188u: case 206u: bw = 5u; bh = 5u; break;
    case 189u: case 207u: bw = 6u; bh = 5u; break;
    case 190u: case 208u: bw = 6u; bh = 6u; break;
    case 192u: case 210u: bw = 8u; bh = 5u; break;
    case 193u: case 211u: bw = 8u; bh = 6u; break;
    case 194u: case 212u: bw = 8u; bh = 8u; break;
    case 195u: case 213u: bw = 10u; bh = 5u; break;
    case 196u: case 214u: bw = 10u; bh = 6u; break;
    case 197u: case 215u: bw = 10u; bh = 8u; break;
    case 198u: case 216u: bw = 10u; bh = 10u; break;
    case 199u: case 217u: bw = 12u; bh = 10u; break;
    case 200u: case 218u: bw = 12u; bh = 12u; break;
    default: return 0;
    }
    if (out_bw) *out_bw = bw;
    if (out_bh) *out_bh = bh;
    if (out_bb) *out_bb = bb;
    return 1;
}

static uint64_t gpu_clamp_compressed_pixels_size(const KernelGpuContext *ctx, const VmiaGpuTexUploadDesc *desc) {
    uint64_t psize = desc->pixels_size;
    if (!ctx || !ctx->objects || desc->texture == 0 || desc->texture >= ctx->capacity) return psize;
    const KernelGpuObject *obj = &ctx->objects[desc->texture];
    if (obj->kind != VMIA_GPU_OBJ_TEXTURE || !obj->desc_data || obj->desc_size < sizeof(VmiaGpuTextureDesc)) return psize;
    VmiaGpuTextureDesc td;
    memcpy(&td, obj->desc_data, sizeof(td));
    uint32_t bw = 1u, bh = 1u, bb = 0u;
    if (!gpu_pixel_format_compressed_block(td.pixel_format, &bw, &bh, &bb)) return psize;
    uint32_t bx = (desc->width + bw - 1u) / bw;
    uint32_t by = (desc->height + bh - 1u) / bh;
    uint32_t row_bytes = bx * bb;
    uint32_t eff_bpr = desc->bytes_per_row ? desc->bytes_per_row : row_bytes;
    uint32_t ud = desc->depth ? desc->depth : 1u;
    uint64_t eff_bpi = desc->bytes_per_image ? desc->bytes_per_image : (uint64_t)eff_bpr * by;
    uint64_t needed = (ud > 1u)
        ? ((uint64_t)(ud - 1u) * eff_bpi + (uint64_t)(by - 1u) * eff_bpr + row_bytes)
        : ((uint64_t)(by - 1u) * eff_bpr + row_bytes);
    if (needed > 0 && psize > needed) return needed;
    return psize;
}

static void fill_default_caps(const KernelGpuContext *ctx, VmiaGpuCaps *caps) {
    memset(caps, 0, sizeof(*caps));
    caps->protocol_version = VMIA_GPU_PROTOCOL_VERSION;
    caps->flags = 2u; // unified_memory
    caps->max_buffer_length = UINT64_C(256) * 1024 * 1024;
    caps->max_texture_dimension_2d = 16384;
    caps->max_threads_per_threadgroup = 1024;
    caps->recommended_max_working_set_size = UINT64_C(2) * 1024 * 1024 * 1024;
    caps->registry_id = UINT64_C(0x10000000c);
    const char *name = "Apple VMIA Virtual GPU";
    memcpy(caps->name, name, strlen(name) + 1);
    if (ctx->backend && ctx->backend->get_caps && ctx->backend_ctx) {
        caps->flags |= 1u; // has_host_backend
        ctx->backend->get_caps(ctx->backend_ctx, caps);
    }
}

static int kernel_gpu_dispatch_inner(KernelGpuContext *ctx, uint32_t op,
                                     const KernelGpuResolveOps *resolve,
                        const uint64_t *in_scalars, uint32_t in_scalar_count,
                        const void *in_struct, size_t in_struct_size,
                        uint64_t *out_scalars, uint32_t *out_scalar_count,
                        void *out_struct, size_t *out_struct_size) {
    if (!ctx) return -1;
    uint32_t max_out_scalars = out_scalar_count ? *out_scalar_count : 0;
    size_t max_out_struct = out_struct_size ? *out_struct_size : 0;
    if (out_scalar_count) *out_scalar_count = 0;
    if (out_struct_size) *out_struct_size = 0;

    switch (op) {
    case VMIA_GPU_OP_GET_CAPS: {
        if (!out_struct || max_out_struct < sizeof(VmiaGpuCaps)) return -1;
        VmiaGpuCaps caps;
        fill_default_caps(ctx, &caps);
        memcpy(out_struct, &caps, sizeof(caps));
        *out_struct_size = sizeof(caps);
        return 0;
    }
    case VMIA_GPU_OP_CREATE_BUFFER: {
        // scalars: [length, options, optional guest_addr]
        // Returns [handle] or [handle, mapped_guest_addr] when guest_addr == 0 and shared fd is used.
        if (in_scalar_count < 1 || !out_scalars || max_out_scalars < 1) return -1;
        uint64_t length = in_scalars[0];
        uint32_t options = in_scalar_count >= 2 ? (uint32_t)in_scalars[1] : 0;
        uint64_t guest_addr = in_scalar_count >= 3 ? in_scalars[2] : 0;
        if (!length || length > UINT64_C(256) * 1024 * 1024) return -1;
        void *bobj = NULL;
        uint64_t mapped_guest_addr = 0;
        if (!guest_addr && ctx->backend && ctx->backend->buffer_create_shared && ctx->backend_ctx &&
            resolve && resolve->map_shared_fd) {
            int fd = -1;
            uint64_t mapped_size = 0;
            if (ctx->backend->buffer_create_shared(ctx->backend_ctx, length, options, &bobj, &fd, &mapped_size) != 0)
                return -1;
            if (fd >= 0) {
                mapped_guest_addr = resolve->map_shared_fd(resolve->ctx, fd, mapped_size);
                if (resolve->close_fd) resolve->close_fd(resolve->ctx, fd);
                if (!mapped_guest_addr) {
                    if (bobj && ctx->backend->object_destroy)
                        ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_BUFFER, bobj);
                    return -1;
                }
            }
        } else {
            void *host_va = NULL;
            if (guest_addr && resolve && resolve->resolve_guest) {
                host_va = resolve->resolve_guest(resolve->ctx, guest_addr, (size_t)length);
                if (!host_va) return -1;
            }
            if (ctx->backend && ctx->backend->buffer_create && ctx->backend_ctx) {
                bobj = ctx->backend->buffer_create(ctx->backend_ctx, host_va, length, options);
                if (!bobj) return -1;
            }
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_BUFFER, length, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_BUFFER, bobj);
            return -1;
        }
        gpu_save_desc(ctx, h, 0, mapped_guest_addr ? mapped_guest_addr : guest_addr, options, 0, NULL, 0);
        out_scalars[0] = h;
        if (mapped_guest_addr && max_out_scalars >= 2) {
            out_scalars[1] = mapped_guest_addr;
            *out_scalar_count = 2;
        } else {
            *out_scalar_count = 1;
        }
        return 0;
    }
    case VMIA_GPU_OP_DESTROY_OBJECT: {
        if (in_scalar_count < 1) return -1;
        uint64_t h = in_scalars[0];
        if (!ctx->objects || h == 0 || h >= ctx->capacity) return 0;
        KernelGpuObject *obj = &ctx->objects[h];
        if (obj->kind != VMIA_GPU_OBJ_NONE) {
            if (obj->backend_obj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, obj->kind, obj->backend_obj);
            else if (!obj->backend_obj)
                kernel_gpu_flush(ctx);
            gpu_obj_clear(obj);
        }
        return 0;
    }
    case VMIA_GPU_OP_CREATE_TEXTURE: {
        if (!out_scalars || max_out_scalars < 1 || !in_struct || in_struct_size < sizeof(VmiaGpuTextureDesc))
            return -1;
        VmiaGpuTextureDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        if (!desc.width || !desc.height || desc.width > 16384 || desc.height > 16384) return -1;
        void *bobj = NULL;
        int used_shared = 0;
        if (desc.guest_pixels_addr && ctx->backend && ctx->backend->texture_create_shared && ctx->backend_ctx &&
            resolve && resolve->resolve_surface_fd) {
            int sfd = -1;
            uint64_t soff = 0, stotal = 0;
            if (resolve->resolve_surface_fd(resolve->ctx, &desc, &sfd, &soff, &stotal) == 0 &&
                sfd >= 0) {
                bobj = ctx->backend->texture_create_shared(ctx->backend_ctx, ctx, &desc, sfd, soff, stotal);
                if (resolve->close_fd) resolve->close_fd(resolve->ctx, sfd);
                if (!bobj) return -1;
                used_shared = 1;
            }
        }
        if (!used_shared) {
            void *pixels_va = NULL;
            if (desc.guest_pixels_addr && desc.pixels_size && resolve && resolve->resolve_guest) {
                pixels_va = resolve->resolve_guest(resolve->ctx, desc.guest_pixels_addr, (size_t)desc.pixels_size);
                if (!pixels_va) return -1;
            }
            if (ctx->backend && ctx->backend->texture_create && ctx->backend_ctx) {
                bobj = ctx->backend->texture_create(ctx->backend_ctx, ctx, &desc, pixels_va);
                if (!bobj) return -1;
            }
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_TEXTURE, desc.pixels_size, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_TEXTURE, bobj);
            return -1;
        }
        gpu_save_desc(ctx, h, 0, 0, 0, 0, &desc, sizeof(desc));
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_CREATE_LIBRARY: {
        // scalars: [guest_data_addr, data_size, is_source, optional lang_version, optional compile_flags]
        if (in_scalar_count < 3 || !out_scalars || max_out_scalars < 1) return -1;
        uint64_t data_addr = in_scalars[0];
        uint64_t data_size = in_scalars[1];
        int is_source = in_scalars[2] != 0;
        uint32_t lang_ver = in_scalar_count >= 4 ? (uint32_t)in_scalars[3] : 0;
        uint32_t cflags = in_scalar_count >= 5 ? (uint32_t)in_scalars[4] : 0;
        if (!data_addr || !data_size || data_size > UINT64_C(256) * 1024 * 1024 ||
            !resolve || !resolve->resolve_guest) return -1;
        const void *host_data = resolve->resolve_guest(resolve->ctx, data_addr, (size_t)data_size);
        if (!host_data) return -1;
        void *bobj = NULL;
        if (ctx->backend && ctx->backend_ctx) {
            if (ctx->backend->library_create_opts)
                bobj = ctx->backend->library_create_opts(ctx->backend_ctx, host_data, (size_t)data_size, is_source, lang_ver, cflags);
            else if (ctx->backend->library_create)
                bobj = ctx->backend->library_create(ctx->backend_ctx, host_data, (size_t)data_size, is_source);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_LIBRARY, data_size, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_LIBRARY, bobj);
            return -1;
        }
        gpu_save_desc(ctx, h, is_source ? 2u : 0u, lang_ver, cflags, 0, host_data, (size_t)data_size);
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_CREATE_STITCHED_LIBRARY: {
        if (in_scalar_count < 2 || !out_scalars || max_out_scalars < 1 || !resolve || !resolve->resolve_guest)
            return -1;
        uint64_t data_va = in_scalars[0];
        uint64_t data_size = in_scalars[1];
        if (!data_va || !data_size || data_size > (32u << 20)) return -1;
        const void *host_data = resolve->resolve_guest(resolve->ctx, data_va, (size_t)data_size);
        if (!host_data) return -1;
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->stitched_library_create && ctx->backend_ctx) {
            bobj = ctx->backend->stitched_library_create(ctx->backend_ctx, ctx, host_data, (size_t)data_size);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_LIBRARY, data_size, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_LIBRARY, bobj);
            return -1;
        }
        gpu_save_desc(ctx, h, 1u, 0, 0, 0, host_data, (size_t)data_size);
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_CREATE_RENDER_PIPELINE: {
        if (!out_scalars || max_out_scalars < 1 || !in_struct || in_struct_size < sizeof(VmiaGpuRenderPipelineDesc))
            return -1;
        VmiaGpuRenderPipelineDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        desc.vertex_function[VMIA_GPU_NAME_MAX - 1] = '\0';
        desc.fragment_function[VMIA_GPU_NAME_MAX - 1] = '\0';
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->render_pipeline_create && ctx->backend_ctx) {
            bobj = ctx->backend->render_pipeline_create(ctx->backend_ctx, ctx, &desc);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_RENDER_PIPELINE, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_RENDER_PIPELINE, bobj);
            return -1;
        }
        gpu_save_desc(ctx, h, 0u, 0, 0, 0, &desc, sizeof(desc));
        out_scalars[0] = h;
        if (max_out_scalars >= 4 && ctx->backend && ctx->backend->pipeline_get_info && ctx->backend_ctx && bobj) {
            VmiaGpuPipelineInfo pi = {0};
            ctx->backend->pipeline_get_info(ctx->backend_ctx, VMIA_GPU_OBJ_RENDER_PIPELINE, bobj, &pi);
            out_scalars[1] = pi.max_total_threads;
            out_scalars[2] = pi.thread_execution_width;
            out_scalars[3] = pi.static_tg_mem_or_imageblock;
            *out_scalar_count = 4;
        } else {
            *out_scalar_count = 1;
        }
        return 0;
    }
    case VMIA_GPU_OP_CREATE_COMPUTE_PIPELINE: {
        if (!out_scalars || max_out_scalars < 1 || !in_struct || in_struct_size < sizeof(VmiaGpuComputePipelineDesc))
            return -1;
        VmiaGpuComputePipelineDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        desc.function_name[VMIA_GPU_NAME_MAX - 1] = '\0';
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->compute_pipeline_create && ctx->backend_ctx) {
            bobj = ctx->backend->compute_pipeline_create(ctx->backend_ctx, ctx, &desc);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_COMPUTE_PIPELINE, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_COMPUTE_PIPELINE, bobj);
            return -1;
        }
        gpu_save_desc(ctx, h, 0u, 0, 0, 0, &desc, sizeof(desc));
        out_scalars[0] = h;
        if (max_out_scalars >= 4 && ctx->backend && ctx->backend->pipeline_get_info && ctx->backend_ctx && bobj) {
            VmiaGpuPipelineInfo pi = {0};
            ctx->backend->pipeline_get_info(ctx->backend_ctx, VMIA_GPU_OBJ_COMPUTE_PIPELINE, bobj, &pi);
            out_scalars[1] = pi.max_total_threads;
            out_scalars[2] = pi.thread_execution_width;
            out_scalars[3] = pi.static_tg_mem_or_imageblock;
            *out_scalar_count = 4;
        } else {
            *out_scalar_count = 1;
        }
        return 0;
    }
    case VMIA_GPU_OP_CREATE_SAMPLER: {
        if (!out_scalars || max_out_scalars < 1 || !in_struct || in_struct_size < sizeof(VmiaGpuSamplerDesc))
            return -1;
        VmiaGpuSamplerDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->sampler_create && ctx->backend_ctx) {
            bobj = ctx->backend->sampler_create(ctx->backend_ctx, &desc);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_SAMPLER, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_SAMPLER, bobj);
            return -1;
        }
        gpu_save_desc(ctx, h, 0u, 0, 0, 0, &desc, sizeof(desc));
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_CREATE_DEPTH_STENCIL: {
        if (!out_scalars || max_out_scalars < 1 || !in_struct || in_struct_size < sizeof(VmiaGpuDepthStencilDesc))
            return -1;
        VmiaGpuDepthStencilDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->depth_stencil_create && ctx->backend_ctx) {
            bobj = ctx->backend->depth_stencil_create(ctx->backend_ctx, &desc);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_DEPTH_STENCIL, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_DEPTH_STENCIL, bobj);
            return -1;
        }
        gpu_save_desc(ctx, h, 0u, 0, 0, 0, &desc, sizeof(desc));
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_SUBMIT: {
        // Optional scalars: [cmd_guest_addr, cmd_len] (for large zero-copy command buffers),
        // or small command buffers passed directly via in_struct.
        const void *cmd_bytes = in_struct;
        size_t cmd_len = in_struct_size;
        if (in_scalar_count >= 2 && in_scalars[0] && in_scalars[1]) {
            if (!resolve || !resolve->resolve_guest || in_scalars[1] > UINT64_C(16) * 1024 * 1024) return -1;
            cmd_bytes = resolve->resolve_guest(resolve->ctx, in_scalars[0], (size_t)in_scalars[1]);
            if (!cmd_bytes) return -1;
            cmd_len = (size_t)in_scalars[1];
        }
        uint64_t fence = ctx->next_fence++;
        if (ctx->backend && ctx->backend->submit && ctx->backend_ctx) {
            int err = ctx->backend->submit(ctx->backend_ctx, ctx, cmd_bytes, cmd_len, &fence);
            if (err) return err;
            __atomic_store_n(&ctx->last_submitted_fence, fence, __ATOMIC_RELEASE);
        } else {
            ctx->completed_fence = fence;
        }
        if (out_scalars && max_out_scalars >= 1) {
            out_scalars[0] = fence;
            *out_scalar_count = 1;
        }
        return 0;
    }
    case VMIA_GPU_OP_WAIT_FENCE: {
        if (in_scalar_count < 1) return -1;
        uint64_t fence = in_scalars[0];
        if (ctx->backend && ctx->backend->wait_fence && ctx->backend_ctx)
            return ctx->backend->wait_fence(ctx->backend_ctx, fence);
        if (fence > ctx->completed_fence) ctx->completed_fence = fence;
        return 0;
    }
    case VMIA_GPU_OP_GET_FUNCTION_TYPE: {
        // scalars: [library_handle], in_struct: NUL-terminated function name
        if (in_scalar_count < 1 || !in_struct || !in_struct_size || !out_scalars || max_out_scalars < 1) return -1;
        void *lib_obj = kernel_gpu_lookup(ctx, (uint32_t)in_scalars[0], VMIA_GPU_OBJ_LIBRARY);
        if (!lib_obj) return -1;
        char name[VMIA_GPU_NAME_MAX];
        size_t n = in_struct_size < sizeof(name) - 1 ? in_struct_size : sizeof(name) - 1;
        memcpy(name, in_struct, n);
        name[n] = '\0';
        uint32_t ftype = 0;
        if (ctx->backend && ctx->backend->get_function_type && ctx->backend_ctx)
            ftype = ctx->backend->get_function_type(ctx->backend_ctx, lib_obj, name);
        out_scalars[0] = ftype;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_GET_ARGBUF_LAYOUT: {
        // scalars: [fn_handle, buf_index], out_struct: VmiaGpuArgBufLayout
        if (in_scalar_count < 2 || !out_struct || !out_struct_size || max_out_struct < sizeof(VmiaGpuArgBufLayout))
            return -1;
        void *fn_obj = kernel_gpu_lookup(ctx, (uint32_t)in_scalars[0], VMIA_GPU_OBJ_FUNCTION);
        if (!fn_obj) return -1;
        VmiaGpuArgBufLayout lay;
        memset(&lay, 0, sizeof(lay));
        if (ctx->backend && ctx->backend->function_get_argbuf_layout && ctx->backend_ctx) {
            if (ctx->backend->function_get_argbuf_layout(ctx->backend_ctx, fn_obj, (uint32_t)in_scalars[1], &lay) != 0)
                return -1;
        } else {
            return -1;
        }
        memcpy(out_struct, &lay, sizeof(lay));
        *out_struct_size = sizeof(lay);
        return 0;
    }
    case VMIA_GPU_OP_GET_FUNC_REFLECTION: {
        // scalars: [fn_handle], out_struct: serialized VmiaGpuReflArg + VmiaGpuReflMember blob
        if (in_scalar_count < 1 || !out_struct || !out_struct_size || !max_out_struct) return -1;
        void *fn_obj = kernel_gpu_lookup(ctx, (uint32_t)in_scalars[0], VMIA_GPU_OBJ_FUNCTION);
        if (!fn_obj) return -1;
        size_t written = 0;
        if (ctx->backend && ctx->backend->function_get_reflection && ctx->backend_ctx) {
            if (ctx->backend->function_get_reflection(ctx->backend_ctx, fn_obj, out_struct, max_out_struct, &written) != 0)
                return -1;
        }
        *out_struct_size = written;
        return 0;
    }
    case VMIA_GPU_OP_CREATE_FUNCTION: {
        // scalars: [guest_desc_addr, desc_bytes_len] -> out_scalars: [func_handle, func_type]
        if (in_scalar_count < 2 || !out_scalars || max_out_scalars < 1) return -1;
        uint64_t addr = in_scalars[0];
        uint64_t len = in_scalars[1];
        if (!addr || len < sizeof(VmiaGpuFunctionDesc) || len > UINT64_C(4) * 1024 * 1024 ||
            !resolve || !resolve->resolve_guest) return -1;
        const void *raw = resolve->resolve_guest(resolve->ctx, addr, (size_t)len);
        if (!raw) return -1;
        VmiaGpuFunctionDesc hdr;
        memcpy(&hdr, raw, sizeof(hdr));
        if (hdr.const_count > 4096 ||
            sizeof(VmiaGpuFunctionDesc) + (uint64_t)hdr.const_count * sizeof(VmiaGpuFuncConst) > len)
            return -1;
        uint32_t ftype = 0;
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->function_create && ctx->backend_ctx) {
            bobj = ctx->backend->function_create(ctx->backend_ctx, ctx, (const VmiaGpuFunctionDesc *)raw,
                                                 (size_t)len, &ftype);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_FUNCTION, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_FUNCTION, bobj);
            return -1;
        }
        gpu_save_desc(ctx, h, 0u, 0, 0, 0, raw, (size_t)len);
        out_scalars[0] = h;
        if (max_out_scalars >= 2) {
            out_scalars[1] = ftype;
            *out_scalar_count = 2;
        } else {
            *out_scalar_count = 1;
        }
        return 0;
    }
    case VMIA_GPU_OP_UPLOAD_TEXTURE: {
        if (!in_struct || in_struct_size < sizeof(VmiaGpuTexUploadDesc)) return -1;
        VmiaGpuTexUploadDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        if (!desc.texture || !desc.width || !desc.height || !desc.guest_pixels_addr || !desc.pixels_size ||
            desc.pixels_size > UINT64_C(64) * 1024 * 1024 || !resolve || !resolve->resolve_guest)
            return -1;
        void *tex_obj = kernel_gpu_lookup(ctx, desc.texture, VMIA_GPU_OBJ_TEXTURE);
        if (!tex_obj) return -1;
        desc.pixels_size = gpu_clamp_compressed_pixels_size(ctx, &desc);
        const void *pixels = resolve->resolve_guest(resolve->ctx, desc.guest_pixels_addr, (size_t)desc.pixels_size);
        if (!pixels) return -1;
        if (ctx->backend && ctx->backend->texture_upload && ctx->backend_ctx)
            return ctx->backend->texture_upload(ctx->backend_ctx, tex_obj, &desc, pixels);
        return 0;
    }
    case VMIA_GPU_OP_CREATE_FENCE: {
        if (!out_scalars || max_out_scalars < 1) return -1;
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->fence_create && ctx->backend_ctx) {
            bobj = ctx->backend->fence_create(ctx->backend_ctx);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_FENCE, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_FENCE, bobj);
            return -1;
        }
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_READ_TEXTURE: {
        if (!in_struct || in_struct_size < sizeof(VmiaGpuTexUploadDesc)) return -1;
        VmiaGpuTexUploadDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        if (!desc.texture || !desc.width || !desc.height || !desc.guest_pixels_addr || !desc.pixels_size ||
            desc.pixels_size > UINT64_C(64) * 1024 * 1024 || !resolve || !resolve->resolve_guest)
            return -1;
        void *tex_obj = kernel_gpu_lookup(ctx, desc.texture, VMIA_GPU_OBJ_TEXTURE);
        if (!tex_obj) return -1;
        desc.pixels_size = gpu_clamp_compressed_pixels_size(ctx, &desc);
        void *out_pixels = resolve->resolve_guest(resolve->ctx, desc.guest_pixels_addr, (size_t)desc.pixels_size);
        if (!out_pixels) return -1;
        if (ctx->backend && ctx->backend->texture_read && ctx->backend_ctx)
            return ctx->backend->texture_read(ctx->backend_ctx, tex_obj, &desc, out_pixels);
        return 0;
    }
    case VMIA_GPU_OP_CREATE_TILE_PIPELINE: {
        if (!out_scalars || max_out_scalars < 1 || !in_struct || in_struct_size < sizeof(VmiaGpuTilePipelineDesc))
            return -1;
        VmiaGpuTilePipelineDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        desc.tile_function[VMIA_GPU_NAME_MAX - 1] = '\0';
        VmiaGpuPipelineInfo pi = {0};
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->tile_pipeline_create && ctx->backend_ctx) {
            bobj = ctx->backend->tile_pipeline_create(ctx->backend_ctx, ctx, &desc, &pi);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_RENDER_PIPELINE, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_RENDER_PIPELINE, bobj);
            return -1;
        }
        gpu_save_desc(ctx, h, 1u, 0, 0, 0, &desc, sizeof(desc));
        out_scalars[0] = h;
        if (max_out_scalars >= 4) {
            out_scalars[1] = pi.max_total_threads;
            out_scalars[2] = pi.thread_execution_width;
            out_scalars[3] = pi.static_tg_mem_or_imageblock;
            *out_scalar_count = 4;
        } else {
            *out_scalar_count = 1;
        }
        return 0;
    }
    case VMIA_GPU_OP_CREATE_EVENT: {
        if (!out_scalars || max_out_scalars < 1) return -1;
        int is_shared = (in_scalar_count >= 1 && in_scalars[0] != 0) ? 1 : 0;
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->event_create && ctx->backend_ctx) {
            bobj = ctx->backend->event_create(ctx->backend_ctx, is_shared);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_EVENT, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_EVENT, bobj);
            return -1;
        }
        gpu_save_desc(ctx, h, is_shared ? 1u : 0u, 0, 0, 0, NULL, 0);
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_EVENT_OP: {
        if (in_scalar_count < 2) return -1;
        void *eobj = kernel_gpu_lookup(ctx, (uint32_t)in_scalars[0], VMIA_GPU_OBJ_EVENT);
        if (!eobj) return -1;
        uint32_t op_kind = (uint32_t)in_scalars[1];
        uint64_t val = in_scalar_count >= 3 ? in_scalars[2] : 0;
        uint64_t timeout_ms = in_scalar_count >= 4 ? in_scalars[3] : 0;
        uint64_t out_val = 0;
        int err = 0;
        if (ctx->backend && ctx->backend->event_op && ctx->backend_ctx)
            err = ctx->backend->event_op(ctx->backend_ctx, eobj, op_kind, val, timeout_ms, &out_val);
        if (err) return err;
        if (op_kind == 1 && ctx->objects && (uint32_t)in_scalars[0] < ctx->capacity)
            ctx->objects[(uint32_t)in_scalars[0]].param0 = val;
        if (out_scalars && max_out_scalars >= 1) {
            out_scalars[0] = out_val;
            *out_scalar_count = 1;
        }
        return 0;
    }
    case VMIA_GPU_OP_GET_LIBRARY_FUNCTIONS: {
        if (in_scalar_count < 1 || !out_struct || !max_out_struct) return -1;
        void *lobj = kernel_gpu_lookup(ctx, (uint32_t)in_scalars[0], VMIA_GPU_OBJ_LIBRARY);
        if (!lobj) return -1;
        size_t written = 0;
        if (ctx->backend && ctx->backend->library_get_functions && ctx->backend_ctx) {
            if (ctx->backend->library_get_functions(ctx->backend_ctx, lobj, (char *)out_struct, max_out_struct, &written) != 0)
                return -1;
        }
        *out_struct_size = written;
        return 0;
    }
    case VMIA_GPU_OP_CREATE_VISIBLE_FUNC_TABLE: {
        // scalars: [pso_handle, pso_kind, func_count]
        if (in_scalar_count < 3 || !out_scalars || max_out_scalars < 1) return -1;
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->vft_create && ctx->backend_ctx) {
            bobj = ctx->backend->vft_create(ctx->backend_ctx, ctx, (uint32_t)in_scalars[0],
                                            (uint32_t)in_scalars[1], (uint32_t)in_scalars[2]);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_VISIBLE_FUNC_TABLE, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_VISIBLE_FUNC_TABLE, bobj);
            return -1;
        }
        gpu_save_desc(ctx, h, 0u, in_scalars[0], in_scalars[1], in_scalars[2], NULL, 0);
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_GET_FUNC_HANDLE: {
        // scalars: [pso_handle, pso_kind, fn_handle]
        if (in_scalar_count < 3 || !out_scalars || max_out_scalars < 1) return -1;
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->func_handle_get && ctx->backend_ctx) {
            bobj = ctx->backend->func_handle_get(ctx->backend_ctx, ctx, (uint32_t)in_scalars[0],
                                                 (uint32_t)in_scalars[1], (uint32_t)in_scalars[2]);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_FUNC_HANDLE, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_FUNC_HANDLE, bobj);
            return -1;
        }
        gpu_save_desc(ctx, h, 0u, in_scalars[0], in_scalars[1], in_scalars[2], NULL, 0);
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    case VMIA_GPU_OP_SET_VISIBLE_FUNC: {
        // scalars: [vft_handle, fh_handle, index]
        if (in_scalar_count < 3) return -1;
        if (ctx->backend && ctx->backend->vft_set_func && ctx->backend_ctx)
            return ctx->backend->vft_set_func(ctx->backend_ctx, ctx, (uint32_t)in_scalars[0],
                                              (uint32_t)in_scalars[1], (uint32_t)in_scalars[2]);
        return 0;
    }
    case VMIA_GPU_OP_CREATE_ICB: {
        if (!out_scalars || max_out_scalars < 1 || !in_struct || in_struct_size < sizeof(VmiaGpuIcbDesc))
            return -1;
        VmiaGpuIcbDesc desc;
        memcpy(&desc, in_struct, sizeof(desc));
        void *bobj = NULL;
        if (ctx->backend && ctx->backend->icb_create && ctx->backend_ctx) {
            bobj = ctx->backend->icb_create(ctx->backend_ctx, &desc);
            if (!bobj) return -1;
        }
        uint32_t h = alloc_handle(ctx, VMIA_GPU_OBJ_ICB, 0, bobj);
        if (!h) {
            if (bobj && ctx->backend && ctx->backend->object_destroy && ctx->backend_ctx)
                ctx->backend->object_destroy(ctx->backend_ctx, VMIA_GPU_OBJ_ICB, bobj);
            return -1;
        }
        gpu_save_desc(ctx, h, 0u, 0, 0, 0, &desc, sizeof(desc));
        out_scalars[0] = h;
        *out_scalar_count = 1;
        return 0;
    }
    default:
        return -1;
    }
}

int kernel_gpu_dispatch(KernelGpuContext *ctx, uint32_t op,
                        const KernelGpuResolveOps *resolve,
                        const uint64_t *in_scalars, uint32_t in_scalar_count,
                        const void *in_struct, size_t in_struct_size,
                        uint64_t *out_scalars, uint32_t *out_scalar_count,
                        void *out_struct, size_t *out_struct_size) {
    if (!ctx) return -1;
    if (!ctx->trace) ctx->trace = calloc(1, sizeof(*ctx->trace));
    KernelGpuTraceRing *ring = ctx->trace;
    VmiaGpuTraceEntry *slot = NULL;
    uint64_t t0 = (resolve && resolve->now_ns) ? resolve->now_ns(resolve->ctx) : 0;
    if (ring) {
        uint64_t seq = atomic_fetch_add_explicit(&ring->head, 1, memory_order_relaxed);
        slot = &ring->entries[seq & (VMIA_GPU_TRACE_RING_SIZE - 1)];
        uint64_t a0 = in_scalar_count >= 1 && in_scalars ? in_scalars[0] : (uint64_t)in_struct_size;
        uint64_t a1 = in_scalar_count >= 2 && in_scalars ? in_scalars[1] : 0;
        if (op == VMIA_GPU_OP_CREATE_TEXTURE && in_struct && in_struct_size >= sizeof(VmiaGpuTextureDesc)) {
            VmiaGpuTextureDesc td;
            memcpy(&td, in_struct, sizeof(td));
            a0 = ((uint64_t)td.pixel_format << 32) | ((uint64_t)(td.width & 0xffffu) << 16) | (td.height & 0xffffu);
            a1 = ((uint64_t)td.usage << 32) | (uint64_t)td.storage_mode;
        } else if ((op == VMIA_GPU_OP_UPLOAD_TEXTURE || op == VMIA_GPU_OP_READ_TEXTURE) &&
                   in_struct && in_struct_size >= sizeof(VmiaGpuTexUploadDesc)) {
            VmiaGpuTexUploadDesc ud;
            memcpy(&ud, in_struct, sizeof(ud));
            a0 = ((uint64_t)ud.texture << 32) | ((uint64_t)(ud.width & 0xffffu) << 16) | (ud.height & 0xffffu);
            a1 = ud.pixels_size;
        }
        *slot = (VmiaGpuTraceEntry){
            .ts_ns = t0,
            .op = op,
            .status = 1, // IN-FLIGHT
            .dur_us = 0,
            .handle = 0,
            .arg0 = a0,
            .arg1 = a1,
        };
    }
    int err = kernel_gpu_dispatch_inner(ctx, op, resolve, in_scalars, in_scalar_count,
                                        in_struct, in_struct_size, out_scalars, out_scalar_count,
                                        out_struct, out_struct_size);
    if (ring && slot) {
        uint64_t t1 = (resolve && resolve->now_ns) ? resolve->now_ns(resolve->ctx) : t0;
        slot->dur_us = t1 >= t0 ? (uint32_t)((t1 - t0) / 1000ULL) : 0;
        slot->handle = (!err && out_scalars && out_scalar_count && *out_scalar_count >= 1)
                           ? (uint32_t)out_scalars[0]
                           : 0;
        slot->status = err;
        atomic_fetch_add_explicit(&ring->total_ops, 1, memory_order_relaxed);
        if (op == VMIA_GPU_OP_SUBMIT)
            atomic_fetch_add_explicit(&ring->total_submits, 1, memory_order_relaxed);
        if (err)
            atomic_fetch_add_explicit(&ring->total_errors, 1, memory_order_relaxed);
    }
    return err;
}

// ---- GPU Context Snapshot Save / Lazy Replay ---------------------------------------------------

static uint32_t gpu_pixel_format_bpp(uint32_t fmt) {
    switch (fmt) {
    case 1: case 10: case 11: case 12: case 13: case 14: return 1; // A8, R8Unorm/Srgb/Snorm/Uint/Sint
    case 20: case 22: case 23: case 24: case 25:                   // R16*
    case 30: case 31: case 32: case 33: case 34:                   // RG8*
    case 40: case 41: case 42: case 43: return 2;                  // B5G6R5 / ABGR4 / BGR5A1
    case 53: case 54: case 55:                                     // R32*
    case 60: case 62: case 63: case 64: case 65:                   // RG16*
    case 70: case 71: case 72: case 73: case 74:                   // RGBA8*
    case 80: case 81:                                              // BGRA8Unorm / BGRA8Unorm_sRGB
    case 90: case 91: case 92: case 93: case 94: return 4;         // RGB10A2 / RG11B10F / RGB9E5 / BGR10A2
    case 103: case 104: case 105:                                  // RG32*
    case 110: case 112: case 113: case 114: case 115: return 8;    // RGBA16*
    case 123: case 124: case 125: return 16;                       // RGBA32*
    default: return 0;
    }
}

static int gpu_all_zero(const unsigned char *p, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (p[i]) return 0;
    return 1;
}

static void gpu_put_blob(SnapshotWriter *out, const void *data, uint32_t size) {
    snapshot_put_u32(out, size);
    if (!size || !data) return;
    if (size >= 256) {
        size_t cap = (size_t)size + (size_t)(size >> 4) + 64u;
        unsigned char *comp = malloc(cap);
        size_t comp_len = 0;
        if (comp && snapshot_lz4_compress(data, size, comp, size, &comp_len) == 0 &&
            comp_len > 0 && comp_len < size) {
            snapshot_put_u8(out, 1); // LZ4
            snapshot_put_u32(out, (uint32_t)comp_len);
            snapshot_put_bytes(out, comp, comp_len);
            free(comp);
            return;
        }
        free(comp);
    }
    snapshot_put_u8(out, 0); // RAW
    snapshot_put_u32(out, size);
    snapshot_put_bytes(out, data, size);
}

static int gpu_get_blob(SnapshotReader *in, void **out_data, uint32_t *out_size, uint32_t max_bytes) {
    *out_data = NULL;
    *out_size = 0;
    uint32_t raw_size = snapshot_get_u32(in);
    if (in->error || raw_size > max_bytes) return -LINUX_EINVAL;
    if (!raw_size) return 0;
    uint8_t codec = snapshot_get_u8(in);
    uint32_t stored = snapshot_get_u32(in);
    if (in->error || !stored || stored > max_bytes) return -LINUX_EINVAL;
    const void *src = snapshot_get_view(in, stored);
    if (in->error || !src) return -LINUX_EINVAL;
    void *dst = malloc(raw_size);
    if (!dst) return -LINUX_ENOMEM;
    if (codec == 0) {
        if (stored != raw_size) { free(dst); return -LINUX_EINVAL; }
        memcpy(dst, src, raw_size);
    } else if (codec == 1) {
        if (snapshot_lz4_decompress(src, stored, dst, raw_size) != 0) { free(dst); return -LINUX_EINVAL; }
    } else {
        free(dst);
        return -LINUX_ENOTSUP;
    }
    *out_data = dst;
    *out_size = raw_size;
    return 0;
}

void kernel_gpu_snapshot_save(KernelGpuContext *ctx, SnapshotWriter *out) {
    if (!out) return;
    if (!ctx || !ctx->objects || !ctx->capacity) {
        snapshot_put_u32(out, 0); // active_count = 0
        return;
    }
    kernel_gpu_flush(ctx);
    uint32_t active = 0;
    for (uint32_t i = 1; i < ctx->capacity; ++i)
        if (ctx->objects[i].kind != VMIA_GPU_OBJ_NONE) ++active;
    snapshot_put_u32(out, active);
    if (!active) return;
    snapshot_put_u32(out, ctx->next_handle);
    snapshot_put_u64(out, ctx->next_fence);
    snapshot_put_u64(out, ctx->completed_fence);
    for (uint32_t i = 1; i < ctx->capacity; ++i) {
        const KernelGpuObject *obj = &ctx->objects[i];
        if (obj->kind == VMIA_GPU_OBJ_NONE) continue;
        snapshot_put_u32(out, i);
        snapshot_put_u32(out, obj->kind);
        snapshot_put_u32(out, obj->flags);
        snapshot_put_u64(out, obj->size);
        snapshot_put_u64(out, obj->param0);
        snapshot_put_u64(out, obj->param1);
        snapshot_put_u64(out, obj->param2);
        gpu_put_blob(out, obj->desc_data, obj->desc_size);

        // Save private GPU-only texture pixels (e.g. glyph atlases, icons) via texture_read.
        void *px = NULL;
        uint32_t px_size = 0, px_bpr = 0;
        if (obj->kind == VMIA_GPU_OBJ_TEXTURE && obj->desc_data &&
            obj->desc_size >= sizeof(VmiaGpuTextureDesc) &&
            ctx->backend && ctx->backend->texture_read && ctx->backend_ctx && obj->backend_obj) {
            VmiaGpuTextureDesc td;
            memcpy(&td, obj->desc_data, sizeof(td));
            uint32_t bpp = gpu_pixel_format_bpp(td.pixel_format);
            if (!td.guest_pixels_addr && bpp && td.width && td.height &&
                (uint64_t)td.width * (uint64_t)td.height <= (2048ULL * 2048ULL)) {
                uint32_t bpr = td.width * bpp;
                uint64_t bytes = (uint64_t)bpr * (uint64_t)td.height;
                if (bytes > 0 && bytes <= (16u << 20)) {
                    unsigned char *buf = calloc(1, (size_t)bytes);
                    if (buf) {
                        VmiaGpuTexUploadDesc ud = {
                            .texture = i,
                            .width = td.width,
                            .height = td.height,
                            .depth = 1,
                            .bytes_per_row = bpr,
                            .bytes_per_image = (uint32_t)bytes,
                            .pixels_size = (uint32_t)bytes,
                        };
                        if (ctx->backend->texture_read(ctx->backend_ctx, obj->backend_obj, &ud, buf) == 0 &&
                            !gpu_all_zero(buf, (size_t)bytes)) {
                            px = buf;
                            px_size = (uint32_t)bytes;
                            px_bpr = bpr;
                        } else {
                            free(buf);
                        }
                    }
                }
            }
        }
        snapshot_put_u32(out, px_bpr);
        gpu_put_blob(out, px, px_size);
        free(px);
    }
}

int kernel_gpu_snapshot_restore(KernelGpuContext *ctx, SnapshotReader *in) {
    if (!ctx || !in) return 0;
    uint32_t active = snapshot_get_u32(in);
    if (in->error) return in->error;
    if (!active) return 0;
    if (active >= VMIA_GPU_MAX_HANDLES) return -LINUX_EINVAL;
    uint32_t next_handle = snapshot_get_u32(in);
    uint64_t next_fence = snapshot_get_u64(in);
    uint64_t completed_fence = snapshot_get_u64(in);
    if (in->error) return in->error;

    memset(ctx, 0, sizeof(*ctx));
    if (gpu_grow_objects(ctx, active + 1u) != 0) return -LINUX_ENOMEM;
    ctx->next_handle = next_handle ? next_handle : 1;
    ctx->next_fence = next_fence ? next_fence : 1;
    ctx->completed_fence = completed_fence;
    ctx->last_submitted_fence = 0;

    for (uint32_t n = 0; n < active; ++n) {
        uint32_t h = snapshot_get_u32(in);
        uint32_t kind = snapshot_get_u32(in);
        uint32_t flags = snapshot_get_u32(in);
        uint64_t size = snapshot_get_u64(in);
        uint64_t p0 = snapshot_get_u64(in);
        uint64_t p1 = snapshot_get_u64(in);
        uint64_t p2 = snapshot_get_u64(in);
        if (in->error || h == 0 || h >= VMIA_GPU_MAX_HANDLES) return -LINUX_EINVAL;
        if (h >= ctx->capacity && gpu_grow_objects(ctx, h + 1u) != 0) return -LINUX_ENOMEM;
        void *desc = NULL;
        uint32_t desc_size = 0;
        int err = gpu_get_blob(in, &desc, &desc_size, 64u << 20);
        if (err) return err;
        uint32_t px_bpr = snapshot_get_u32(in);
        void *px = NULL;
        uint32_t px_size = 0;
        err = gpu_get_blob(in, &px, &px_size, 16u << 20);
        if (err) { free(desc); return err; }
        ctx->objects[h] = (KernelGpuObject){
            .kind = kind,
            .flags = flags,
            .size = size,
            .backend_obj = NULL,
            .param0 = p0,
            .param1 = p1,
            .param2 = p2,
            .desc_data = desc,
            .desc_size = desc_size,
            .pixel_data = px,
            .pixel_size = px_size,
            .pixel_bpr = px_bpr,
        };
    }
    ctx->restored_pending = 1;
    return 0;
}

static int gpu_materialize_object(KernelGpuContext *ctx, uint32_t h, const KernelGpuResolveOps *resolve) {
    if (!ctx || !ctx->objects || h == 0 || h >= ctx->capacity || !ctx->backend || !ctx->backend_ctx)
        return -1;
    KernelGpuObject *obj = &ctx->objects[h];
    if (obj->kind == VMIA_GPU_OBJ_NONE || obj->backend_obj) return 0;

    void *bobj = NULL;
    switch (obj->kind) {
    case VMIA_GPU_OBJ_BUFFER: {
        void *host_va = NULL;
        if (obj->param0 && resolve && resolve->resolve_guest)
            host_va = resolve->resolve_guest(resolve->ctx, obj->param0, (size_t)obj->size);
        if (ctx->backend->buffer_create)
            bobj = ctx->backend->buffer_create(ctx->backend_ctx, host_va, obj->size, (uint32_t)obj->param1);
        break;
    }
    case VMIA_GPU_OBJ_TEXTURE: {
        if (!obj->desc_data || obj->desc_size < sizeof(VmiaGpuTextureDesc)) return -1;
        VmiaGpuTextureDesc desc;
        memcpy(&desc, obj->desc_data, sizeof(desc));
        int used_shared = 0;
        if (desc.guest_pixels_addr && ctx->backend->texture_create_shared && resolve && resolve->resolve_surface_fd) {
            int sfd = -1;
            uint64_t soff = 0, stotal = 0;
            if (resolve->resolve_surface_fd(resolve->ctx, &desc, &sfd, &soff, &stotal) == 0 && sfd >= 0) {
                bobj = ctx->backend->texture_create_shared(ctx->backend_ctx, ctx, &desc, sfd, soff, stotal);
                if (resolve->close_fd) resolve->close_fd(resolve->ctx, sfd);
                used_shared = (bobj != NULL);
            }
        }
        if (!used_shared && ctx->backend->texture_create) {
            void *pixels_va = NULL;
            if (desc.guest_pixels_addr && desc.pixels_size && resolve && resolve->resolve_guest)
                pixels_va = resolve->resolve_guest(resolve->ctx, desc.guest_pixels_addr, (size_t)desc.pixels_size);
            bobj = ctx->backend->texture_create(ctx->backend_ctx, ctx, &desc, pixels_va);
        }
        if (bobj && obj->pixel_data && obj->pixel_size && ctx->backend->texture_upload) {
            VmiaGpuTexUploadDesc ud = {
                .texture = h,
                .width = desc.width,
                .height = desc.height,
                .depth = 1,
                .bytes_per_row = obj->pixel_bpr,
                .bytes_per_image = obj->pixel_size,
                .pixels_size = obj->pixel_size,
            };
            (void)ctx->backend->texture_upload(ctx->backend_ctx, bobj, &ud, obj->pixel_data);
            free(obj->pixel_data);
            obj->pixel_data = NULL;
            obj->pixel_size = 0;
        }
        break;
    }
    case VMIA_GPU_OBJ_LIBRARY: {
        if (!obj->desc_data || !obj->desc_size) return -1;
        if (obj->flags & 1u) {
            if (ctx->backend->stitched_library_create)
                bobj = ctx->backend->stitched_library_create(ctx->backend_ctx, ctx, obj->desc_data, obj->desc_size);
        } else {
            int is_source = (obj->flags & 2u) != 0;
            if (ctx->backend->library_create_opts)
                bobj = ctx->backend->library_create_opts(ctx->backend_ctx, obj->desc_data, obj->desc_size,
                                                         is_source, (uint32_t)obj->param0, (uint32_t)obj->param1);
            else if (ctx->backend->library_create)
                bobj = ctx->backend->library_create(ctx->backend_ctx, obj->desc_data, obj->desc_size, is_source);
        }
        break;
    }
    case VMIA_GPU_OBJ_FUNCTION: {
        if (!obj->desc_data || obj->desc_size < sizeof(VmiaGpuFunctionDesc)) return -1;
        uint32_t ftype = 0;
        if (ctx->backend->function_create)
            bobj = ctx->backend->function_create(ctx->backend_ctx, ctx,
                                                 (const VmiaGpuFunctionDesc *)obj->desc_data, obj->desc_size, &ftype);
        break;
    }
    case VMIA_GPU_OBJ_RENDER_PIPELINE: {
        if (!obj->desc_data) return -1;
        if (obj->flags & 1u) {
            if (obj->desc_size < sizeof(VmiaGpuTilePipelineDesc)) return -1;
            VmiaGpuPipelineInfo pi = {0};
            if (ctx->backend->tile_pipeline_create)
                bobj = ctx->backend->tile_pipeline_create(ctx->backend_ctx, ctx,
                                                          (const VmiaGpuTilePipelineDesc *)obj->desc_data, &pi);
        } else {
            if (obj->desc_size < sizeof(VmiaGpuRenderPipelineDesc)) return -1;
            if (ctx->backend->render_pipeline_create)
                bobj = ctx->backend->render_pipeline_create(ctx->backend_ctx, ctx,
                                                            (const VmiaGpuRenderPipelineDesc *)obj->desc_data);
        }
        break;
    }
    case VMIA_GPU_OBJ_COMPUTE_PIPELINE: {
        if (!obj->desc_data || obj->desc_size < sizeof(VmiaGpuComputePipelineDesc)) return -1;
        if (ctx->backend->compute_pipeline_create)
            bobj = ctx->backend->compute_pipeline_create(ctx->backend_ctx, ctx,
                                                         (const VmiaGpuComputePipelineDesc *)obj->desc_data);
        break;
    }
    case VMIA_GPU_OBJ_SAMPLER:
        if (obj->desc_data && obj->desc_size >= sizeof(VmiaGpuSamplerDesc) && ctx->backend->sampler_create)
            bobj = ctx->backend->sampler_create(ctx->backend_ctx, (const VmiaGpuSamplerDesc *)obj->desc_data);
        break;
    case VMIA_GPU_OBJ_DEPTH_STENCIL:
        if (obj->desc_data && obj->desc_size >= sizeof(VmiaGpuDepthStencilDesc) && ctx->backend->depth_stencil_create)
            bobj = ctx->backend->depth_stencil_create(ctx->backend_ctx, (const VmiaGpuDepthStencilDesc *)obj->desc_data);
        break;
    case VMIA_GPU_OBJ_FENCE:
        if (ctx->backend->fence_create) bobj = ctx->backend->fence_create(ctx->backend_ctx);
        break;
    case VMIA_GPU_OBJ_EVENT:
        if (ctx->backend->event_create) {
            bobj = ctx->backend->event_create(ctx->backend_ctx, (obj->flags & 1u) != 0);
            if (bobj && obj->param0 && ctx->backend->event_op) {
                uint64_t dummy = 0;
                (void)ctx->backend->event_op(ctx->backend_ctx, bobj, 1, obj->param0, 0, &dummy);
            }
        }
        break;
    case VMIA_GPU_OBJ_VISIBLE_FUNC_TABLE:
        if (ctx->backend->vft_create)
            bobj = ctx->backend->vft_create(ctx->backend_ctx, ctx, (uint32_t)obj->param0,
                                            (uint32_t)obj->param1, (uint32_t)obj->param2);
        break;
    case VMIA_GPU_OBJ_FUNC_HANDLE:
        if (ctx->backend->func_handle_get)
            bobj = ctx->backend->func_handle_get(ctx->backend_ctx, ctx, (uint32_t)obj->param0,
                                                 (uint32_t)obj->param1, (uint32_t)obj->param2);
        break;
    case VMIA_GPU_OBJ_ICB:
        if (obj->desc_data && obj->desc_size >= sizeof(VmiaGpuIcbDesc) && ctx->backend->icb_create)
            bobj = ctx->backend->icb_create(ctx->backend_ctx, (const VmiaGpuIcbDesc *)obj->desc_data);
        break;
    default:
        break;
    }
    obj->backend_obj = bobj;
    return bobj ? 0 : -1;
}

int kernel_gpu_ensure_restored(KernelGpuContext *ctx, const KernelGpuBackend *backend,
                               const KernelGpuResolveOps *resolve) {
    if (!ctx || !ctx->restored_pending) return 0;
    if (!ctx->backend) ctx->backend = backend;
    if (!ctx->backend_ctx && ctx->backend && ctx->backend->context_create)
        ctx->backend_ctx = ctx->backend->context_create();
    if (!ctx->backend || !ctx->backend_ctx) return -1;
    // Materialize objects that need guest VA / surface fd resolution (BUFFER, TEXTURE) plus
    // lightweight state objects eagerly; LIBRARY / FUNCTION / PIPELINE / VFT / FUNC_HANDLE
    // materialize lazily inside kernel_gpu_lookup() on first actual use!
    for (uint32_t i = 1; i < ctx->capacity; ++i) {
        uint32_t k = ctx->objects[i].kind;
        if (k == VMIA_GPU_OBJ_BUFFER || k == VMIA_GPU_OBJ_TEXTURE ||
            k == VMIA_GPU_OBJ_SAMPLER || k == VMIA_GPU_OBJ_DEPTH_STENCIL ||
            k == VMIA_GPU_OBJ_FENCE || k == VMIA_GPU_OBJ_EVENT || k == VMIA_GPU_OBJ_ICB)
            (void)gpu_materialize_object(ctx, i, resolve);
    }
    ctx->restored_pending = 0;
    return 0;
}
