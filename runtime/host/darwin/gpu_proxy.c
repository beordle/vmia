#include "gpu_ipc.h"
#include "gpu_metal.h"
#include "instance_shared.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct {
    uint32_t srv_handle;
    void *host_va;
    size_t length;
} ProxyShadowBuf;

enum { PROXY_MAX_SHADOW_BUFS = 512 };

typedef struct {
    int sock;              // >= 0: proxied to clean supervisor gpu_server; < 0: direct in-process Metal
    void *direct_ctx;      // used only when sock < 0 (standalone `vmia run`)
    pthread_mutex_t lock;
    ProxyShadowBuf shadow_bufs[PROXY_MAX_SHADOW_BUFS];
} GpuProxyCtx;

static int send_all_fd(int sock, const void *buf, size_t len, int fd) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        struct iovec iov = {.iov_base = (void *)(p + sent), .iov_len = len - sent};
        struct msghdr msg = {0};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        union {
            char buf[CMSG_SPACE(sizeof(int))];
            struct cmsghdr align;
        } cbuf;
        if (fd >= 0 && sent == 0) {
            memset(&cbuf, 0, sizeof(cbuf));
            msg.msg_control = cbuf.buf;
            msg.msg_controllen = sizeof(cbuf.buf);
            struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
            cmsg->cmsg_level = SOL_SOCKET;
            cmsg->cmsg_type = SCM_RIGHTS;
            cmsg->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));
        }
        ssize_t n = sendmsg(sock, &msg, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

static int recv_all_fd(int sock, void *buf, size_t len, int *out_fd) {
    if (out_fd) *out_fd = -1;
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        struct iovec iov = {.iov_base = p + got, .iov_len = len - got};
        struct msghdr msg = {0};
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        union {
            char buf[CMSG_SPACE(sizeof(int))];
            struct cmsghdr align;
        } cbuf;
        if (out_fd && *out_fd < 0) {
            msg.msg_control = cbuf.buf;
            msg.msg_controllen = sizeof(cbuf.buf);
        }
        ssize_t n = recvmsg(sock, &msg, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        if (out_fd && *out_fd < 0 && msg.msg_controllen > 0) {
            for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
                if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
                    c->cmsg_len >= CMSG_LEN(sizeof(int))) {
                    int fd = -1;
                    memcpy(&fd, CMSG_DATA(c), sizeof(int));
                    *out_fd = fd;
                }
            }
        }
        got += (size_t)n;
    }
    return 0;
}

static int proxy_rpc(GpuProxyCtx *pctx, const GpuIpcReq *req, const void *payload, int send_fd,
                     GpuIpcResp *resp, void *out_buf, size_t out_cap, int *out_fd) {
    if (out_fd) *out_fd = -1;
    pthread_mutex_lock(&pctx->lock);
    int err = send_all_fd(pctx->sock, req, sizeof(*req), send_fd);
    if (!err && payload && req->payload_len > 0)
        err = send_all_fd(pctx->sock, payload, req->payload_len, -1);
    if (!err) err = recv_all_fd(pctx->sock, resp, sizeof(*resp), out_fd);
    if (!err && resp->magic != GPU_IPC_MAGIC) err = -1;
    if (!err && resp->payload_len > 0) {
        if (!out_buf || resp->payload_len > out_cap) {
            err = -1;
        } else {
            err = recv_all_fd(pctx->sock, out_buf, resp->payload_len, NULL);
        }
    }
    pthread_mutex_unlock(&pctx->lock);
    if (err && out_fd && *out_fd >= 0) {
        close(*out_fd);
        *out_fd = -1;
    }
    return err ? -1 : resp->status;
}

static uint32_t srv_handle(const KernelGpuContext *gctx, uint32_t client_handle, uint32_t kind) {
    if (!client_handle) return 0;
    return (uint32_t)(uintptr_t)kernel_gpu_lookup(gctx, client_handle, kind);
}

static void *proxy_context_create(void) {
    GpuProxyCtx *pctx = calloc(1, sizeof(*pctx));
    if (!pctx) return NULL;
    pthread_mutex_init(&pctx->lock, NULL);
    pctx->sock = darwin_instance_gpu_connect();
    if (pctx->sock >= 0) {
        int one = 1;
        setsockopt(pctx->sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
    if (pctx->sock < 0) {
        // Standalone `vmia run` without boot-darwin supervisor: direct in-process Metal.
        pctx->direct_ctx = darwin_host_metal_backend.context_create();
        if (!pctx->direct_ctx) {
            pthread_mutex_destroy(&pctx->lock);
            free(pctx);
            return NULL;
        }
    }
    return pctx;
}

static void proxy_context_destroy(void *vctx) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx) return;
    if (pctx->sock >= 0) {
        close(pctx->sock);
        pctx->sock = -1;
    }
    if (pctx->direct_ctx) {
        darwin_host_metal_backend.context_destroy(pctx->direct_ctx);
        pctx->direct_ctx = NULL;
    }
    pthread_mutex_destroy(&pctx->lock);
    free(pctx);
}

static void proxy_get_caps(void *vctx, VmiaGpuCaps *caps) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !caps) return;
    if (pctx->sock < 0) {
        darwin_host_metal_backend.get_caps(pctx->direct_ctx, caps);
        return;
    }
    GpuIpcReq req = {.magic = GPU_IPC_MAGIC, .op = GPU_IPC_GET_CAPS};
    GpuIpcResp resp = {0};
    proxy_rpc(pctx, &req, NULL, -1, &resp, caps, sizeof(*caps), NULL);
}

static void *proxy_buffer_create(void *vctx, void *shared_host_va, uint64_t length, uint32_t options) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx) return NULL;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.buffer_create(pctx->direct_ctx, shared_host_va, length, options);
    GpuIpcReq req = {.magic = GPU_IPC_MAGIC, .op = GPU_IPC_CREATE_BUFFER_MEM, .arg0 = length, .arg1 = options};
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, NULL, -1, &resp, NULL, 0, NULL) != 0 || !resp.res0) return NULL;
    uint32_t sh = (uint32_t)resp.res0;
    if (shared_host_va && length > 0 && length <= 16u * 1024u * 1024u) {
        for (size_t i = 0; i < PROXY_MAX_SHADOW_BUFS; ++i) {
            if (!pctx->shadow_bufs[i].srv_handle) {
                pctx->shadow_bufs[i] = (ProxyShadowBuf){.srv_handle = sh, .host_va = shared_host_va, .length = (size_t)length};
                break;
            }
        }
    }
    return (void *)(uintptr_t)sh;
}

static int proxy_buffer_create_shared(void *vctx, uint64_t length, uint32_t options,
                                      void **out_obj, int *out_fd, uint64_t *out_mapped_size) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !out_obj || !out_fd || !out_mapped_size) return -1;
    if (pctx->sock < 0) {
        // Standalone direct mode: create unlinked shared fd in-process and wrap via newBufferWithBytesNoCopy.
        size_t page = (size_t)sysconf(_SC_PAGESIZE);
        if (!page) page = 16384;
        size_t aligned = ((size_t)length + page - 1) & ~(page - 1);
        if (!aligned) aligned = page;
        char tmpl[] = "/tmp/vmia-gpu-XXXXXX";
        int fd = mkstemp(tmpl);
        if (fd < 0) return -1;
        unlink(tmpl);
        if (ftruncate(fd, (off_t)aligned) != 0) {
            close(fd);
            return -1;
        }
        void *ptr = mmap(NULL, aligned, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (ptr == MAP_FAILED) {
            close(fd);
            return -1;
        }
        void *bobj = darwin_host_metal_backend.buffer_create(pctx->direct_ctx, ptr, length, options);
        if (!bobj) {
            munmap(ptr, aligned);
            close(fd);
            return -1;
        }
        *out_obj = bobj;
        *out_fd = fd;
        *out_mapped_size = aligned;
        return 0;
    }
    GpuIpcReq req = {.magic = GPU_IPC_MAGIC, .op = GPU_IPC_CREATE_BUFFER_SHARED, .arg0 = length, .arg1 = options};
    GpuIpcResp resp = {0};
    int fd = -1;
    if (proxy_rpc(pctx, &req, NULL, -1, &resp, NULL, 0, &fd) != 0 || !resp.res0 || fd < 0) {
        if (fd >= 0) close(fd);
        return -1;
    }
    *out_obj = (void *)(uintptr_t)resp.res0;
    *out_fd = fd;
    *out_mapped_size = resp.res1;
    return 0;
}

static void *proxy_texture_create(void *vctx, const KernelGpuContext *gctx, const VmiaGpuTextureDesc *desc, void *shared_pixels_host_va) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !desc) return NULL;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.texture_create(pctx->direct_ctx, gctx, desc, shared_pixels_host_va);
    VmiaGpuTextureDesc xdesc = *desc;
    if (xdesc.backing_buffer) xdesc.backing_buffer = srv_handle(gctx, xdesc.backing_buffer, VMIA_GPU_OBJ_BUFFER);
    if (xdesc.parent_texture) xdesc.parent_texture = srv_handle(gctx, xdesc.parent_texture, VMIA_GPU_OBJ_TEXTURE);
    GpuIpcReq req = {.magic = GPU_IPC_MAGIC, .op = GPU_IPC_CREATE_TEXTURE_MEM, .payload_len = sizeof(xdesc)};
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, &xdesc, -1, &resp, NULL, 0, NULL) != 0 || !resp.res0) return NULL;
    return (void *)(uintptr_t)resp.res0;
}

static void *proxy_texture_create_shared(void *vctx, const KernelGpuContext *gctx, const VmiaGpuTextureDesc *desc,
                                         int fd, uint64_t fd_offset, uint64_t fd_total_size) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !desc || fd < 0) return NULL;
    if (pctx->sock < 0) {
        void *ptr = mmap(NULL, (size_t)fd_total_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (ptr == MAP_FAILED) return NULL;
        return darwin_host_metal_backend.texture_create(pctx->direct_ctx, gctx, desc, (uint8_t *)ptr + fd_offset);
    }
    VmiaGpuTextureDesc xdesc = *desc;
    if (xdesc.backing_buffer) xdesc.backing_buffer = srv_handle(gctx, xdesc.backing_buffer, VMIA_GPU_OBJ_BUFFER);
    if (xdesc.parent_texture) xdesc.parent_texture = srv_handle(gctx, xdesc.parent_texture, VMIA_GPU_OBJ_TEXTURE);
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_CREATE_TEXTURE_SHARED,
        .payload_len = sizeof(xdesc),
        .arg0 = fd_offset,
        .arg1 = fd_total_size,
    };
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, &xdesc, fd, &resp, NULL, 0, NULL) != 0 || !resp.res0) return NULL;
    return (void *)(uintptr_t)resp.res0;
}

static void *proxy_library_create(void *vctx, const void *data, size_t size, int is_source) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !data || !size) return NULL;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.library_create(pctx->direct_ctx, data, size, is_source);
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_CREATE_LIBRARY,
        .payload_len = (uint32_t)size,
        .arg0 = is_source ? 1u : 0u,
    };
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, data, -1, &resp, NULL, 0, NULL) != 0 || !resp.res0) return NULL;
    return (void *)(uintptr_t)resp.res0;
}

static uint32_t proxy_get_function_type(void *vctx, void *lib_obj, const char *name) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !lib_obj || !name) return 0;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.get_function_type(pctx->direct_ctx, lib_obj, name);
    size_t n = strlen(name) + 1;
    if (n > VMIA_GPU_NAME_MAX) n = VMIA_GPU_NAME_MAX;
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_GET_FUNCTION_TYPE,
        .payload_len = (uint32_t)n,
        .arg0 = (uint64_t)(uintptr_t)lib_obj,
    };
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, name, -1, &resp, NULL, 0, NULL) != 0) return 0;
    return (uint32_t)resp.res0;
}

static void *proxy_function_create(void *vctx, const KernelGpuContext *gctx,
                                   const VmiaGpuFunctionDesc *desc, size_t desc_bytes,
                                   uint32_t *out_func_type) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !desc || desc_bytes < sizeof(*desc)) return NULL;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.function_create(pctx->direct_ctx, gctx, desc, desc_bytes, out_func_type);
    uint8_t *copy = malloc(desc_bytes);
    if (!copy) return NULL;
    memcpy(copy, desc, desc_bytes);
    VmiaGpuFunctionDesc hdr;
    memcpy(&hdr, copy, sizeof(hdr));
    hdr.library = srv_handle(gctx, hdr.library, VMIA_GPU_OBJ_LIBRARY);
    memcpy(copy, &hdr, sizeof(hdr));
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_CREATE_FUNCTION,
        .payload_len = (uint32_t)desc_bytes,
    };
    GpuIpcResp resp = {0};
    int err = proxy_rpc(pctx, &req, copy, -1, &resp, NULL, 0, NULL);
    free(copy);
    if (err != 0 || !resp.res0) return NULL;
    if (out_func_type) *out_func_type = (uint32_t)resp.res1;
    return (void *)(uintptr_t)resp.res0;
}

static void *proxy_render_pipeline_create(void *vctx, const KernelGpuContext *gctx,
                                          const VmiaGpuRenderPipelineDesc *desc) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !desc) return NULL;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.render_pipeline_create(pctx->direct_ctx, gctx, desc);
    VmiaGpuRenderPipelineDesc translated = *desc;
    translated.vertex_library = srv_handle(gctx, desc->vertex_library, VMIA_GPU_OBJ_LIBRARY);
    translated.fragment_library = srv_handle(gctx, desc->fragment_library, VMIA_GPU_OBJ_LIBRARY);
    translated.vertex_function_handle = srv_handle(gctx, desc->vertex_function_handle, VMIA_GPU_OBJ_FUNCTION);
    translated.fragment_function_handle = srv_handle(gctx, desc->fragment_function_handle, VMIA_GPU_OBJ_FUNCTION);
    uint32_t lfc = desc->linked_function_count < 16 ? desc->linked_function_count : 16;
    translated.linked_function_count = lfc;
    for (uint32_t i = 0; i < lfc; ++i)
        translated.linked_functions[i] = srv_handle(gctx, desc->linked_functions[i], VMIA_GPU_OBJ_FUNCTION);
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_CREATE_RENDER_PIPELINE,
        .payload_len = sizeof(translated),
    };
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, &translated, -1, &resp, NULL, 0, NULL) != 0 || !resp.res0) return NULL;
    return (void *)(uintptr_t)resp.res0;
}

static void *proxy_compute_pipeline_create(void *vctx, const KernelGpuContext *gctx,
                                           const VmiaGpuComputePipelineDesc *desc) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !desc) return NULL;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.compute_pipeline_create(pctx->direct_ctx, gctx, desc);
    VmiaGpuComputePipelineDesc translated = *desc;
    translated.library = srv_handle(gctx, desc->library, VMIA_GPU_OBJ_LIBRARY);
    translated.function_handle = srv_handle(gctx, desc->function_handle, VMIA_GPU_OBJ_FUNCTION);
    uint32_t lfc = desc->linked_function_count < 16 ? desc->linked_function_count : 16;
    translated.linked_function_count = lfc;
    for (uint32_t i = 0; i < lfc; ++i)
        translated.linked_functions[i] = srv_handle(gctx, desc->linked_functions[i], VMIA_GPU_OBJ_FUNCTION);
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_CREATE_COMPUTE_PIPELINE,
        .payload_len = sizeof(translated),
    };
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, &translated, -1, &resp, NULL, 0, NULL) != 0 || !resp.res0) return NULL;
    return (void *)(uintptr_t)resp.res0;
}

static void *proxy_sampler_create(void *vctx, const VmiaGpuSamplerDesc *desc) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !desc) return NULL;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.sampler_create(pctx->direct_ctx, desc);
    GpuIpcReq req = {.magic = GPU_IPC_MAGIC, .op = GPU_IPC_CREATE_SAMPLER, .payload_len = sizeof(*desc)};
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, desc, -1, &resp, NULL, 0, NULL) != 0 || !resp.res0) return NULL;
    return (void *)(uintptr_t)resp.res0;
}

static void *proxy_depth_stencil_create(void *vctx, const VmiaGpuDepthStencilDesc *desc) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !desc) return NULL;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.depth_stencil_create(pctx->direct_ctx, desc);
    GpuIpcReq req = {.magic = GPU_IPC_MAGIC, .op = GPU_IPC_CREATE_DEPTH_STENCIL, .payload_len = sizeof(*desc)};
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, desc, -1, &resp, NULL, 0, NULL) != 0 || !resp.res0) return NULL;
    return (void *)(uintptr_t)resp.res0;
}

static void *proxy_fence_create(void *vctx) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx) return NULL;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.fence_create(pctx->direct_ctx);
    GpuIpcReq req = {.magic = GPU_IPC_MAGIC, .op = GPU_IPC_CREATE_FENCE};
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, NULL, -1, &resp, NULL, 0, NULL) != 0 || !resp.res0) return NULL;
    return (void *)(uintptr_t)resp.res0;
}

static void proxy_object_destroy(void *vctx, uint32_t kind, void *backend_obj) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !backend_obj) return;
    if (pctx->sock < 0) {
        darwin_host_metal_backend.object_destroy(pctx->direct_ctx, kind, backend_obj);
        return;
    }
    uint32_t sh = (uint32_t)(uintptr_t)backend_obj;
    if (kind == VMIA_GPU_OBJ_BUFFER) {
        for (size_t i = 0; i < PROXY_MAX_SHADOW_BUFS; ++i) {
            if (pctx->shadow_bufs[i].srv_handle == sh) {
                pctx->shadow_bufs[i] = (ProxyShadowBuf){0};
                break;
            }
        }
    }
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_DESTROY_OBJECT,
        .arg0 = sh,
    };
    GpuIpcResp resp = {0};
    proxy_rpc(pctx, &req, NULL, -1, &resp, NULL, 0, NULL);
}

static void translate_cmd_stream(const KernelGpuContext *gctx, uint8_t *buf, size_t len) {
    size_t off = 0;
    while (off + sizeof(VmiaGpuCmdHeader) <= len) {
        VmiaGpuCmdHeader hdr;
        memcpy(&hdr, buf + off, sizeof(hdr));
        if (hdr.size < sizeof(VmiaGpuCmdHeader) || off + hdr.size > len) break;
        uint8_t *cmd = buf + off;
        switch (hdr.op) {
        case VMIA_GPU_CMD_BEGIN_RENDER_PASS:
            if (hdr.size >= sizeof(VmiaGpuCmdBeginRenderPass)) {
                VmiaGpuCmdBeginRenderPass rp;
                memcpy(&rp, cmd, sizeof(rp));
                for (uint32_t i = 0; i < rp.color_count && i < VMIA_GPU_MAX_COLOR_ATTACHMENTS; ++i) {
                    rp.colors[i].texture = srv_handle(gctx, rp.colors[i].texture, VMIA_GPU_OBJ_TEXTURE);
                    rp.colors[i].resolve_texture = srv_handle(gctx, rp.colors[i].resolve_texture, VMIA_GPU_OBJ_TEXTURE);
                }
                rp.depth_texture = srv_handle(gctx, rp.depth_texture, VMIA_GPU_OBJ_TEXTURE);
                rp.depth_resolve_texture = srv_handle(gctx, rp.depth_resolve_texture, VMIA_GPU_OBJ_TEXTURE);
                rp.stencil_texture = srv_handle(gctx, rp.stencil_texture, VMIA_GPU_OBJ_TEXTURE);
                rp.stencil_resolve_texture = srv_handle(gctx, rp.stencil_resolve_texture, VMIA_GPU_OBJ_TEXTURE);
                rp.visibility_result_buffer = srv_handle(gctx, rp.visibility_result_buffer, VMIA_GPU_OBJ_BUFFER);
                memcpy(cmd, &rp, sizeof(rp));
            }
            break;
        case VMIA_GPU_CMD_SET_RENDER_PIPELINE:
            if (hdr.size >= sizeof(VmiaGpuCmdHandle)) {
                VmiaGpuCmdHandle ch;
                memcpy(&ch, cmd, sizeof(ch));
                ch.handle = srv_handle(gctx, ch.handle, VMIA_GPU_OBJ_RENDER_PIPELINE);
                memcpy(cmd, &ch, sizeof(ch));
            }
            break;
        case VMIA_GPU_CMD_SET_DEPTH_STENCIL:
            if (hdr.size >= sizeof(VmiaGpuCmdHandle)) {
                VmiaGpuCmdHandle ch;
                memcpy(&ch, cmd, sizeof(ch));
                ch.handle = srv_handle(gctx, ch.handle, VMIA_GPU_OBJ_DEPTH_STENCIL);
                memcpy(cmd, &ch, sizeof(ch));
            }
            break;
        case VMIA_GPU_CMD_SET_COMPUTE_PIPELINE:
            if (hdr.size >= sizeof(VmiaGpuCmdHandle)) {
                VmiaGpuCmdHandle ch;
                memcpy(&ch, cmd, sizeof(ch));
                ch.handle = srv_handle(gctx, ch.handle, VMIA_GPU_OBJ_COMPUTE_PIPELINE);
                memcpy(cmd, &ch, sizeof(ch));
            }
            break;
        case VMIA_GPU_CMD_SET_VERTEX_BUFFER:
        case VMIA_GPU_CMD_SET_FRAGMENT_BUFFER:
        case VMIA_GPU_CMD_SET_COMPUTE_BUFFER:
            if (hdr.size >= sizeof(VmiaGpuCmdBindBuffer)) {
                VmiaGpuCmdBindBuffer bb;
                memcpy(&bb, cmd, sizeof(bb));
                bb.handle = srv_handle(gctx, bb.handle, VMIA_GPU_OBJ_BUFFER);
                memcpy(cmd, &bb, sizeof(bb));
            }
            break;
        case VMIA_GPU_CMD_SET_VERTEX_TEXTURE:
        case VMIA_GPU_CMD_SET_FRAGMENT_TEXTURE:
        case VMIA_GPU_CMD_SET_COMPUTE_TEXTURE:
            if (hdr.size >= sizeof(VmiaGpuCmdBindSlot)) {
                VmiaGpuCmdBindSlot bs;
                memcpy(&bs, cmd, sizeof(bs));
                bs.handle = srv_handle(gctx, bs.handle, VMIA_GPU_OBJ_TEXTURE);
                memcpy(cmd, &bs, sizeof(bs));
            }
            break;
        case VMIA_GPU_CMD_SET_VERTEX_SAMPLER:
        case VMIA_GPU_CMD_SET_FRAGMENT_SAMPLER:
        case VMIA_GPU_CMD_SET_COMPUTE_SAMPLER:
            if (hdr.size >= sizeof(VmiaGpuCmdBindSlot)) {
                VmiaGpuCmdBindSlot bs;
                memcpy(&bs, cmd, sizeof(bs));
                bs.handle = srv_handle(gctx, bs.handle, VMIA_GPU_OBJ_SAMPLER);
                memcpy(cmd, &bs, sizeof(bs));
            }
            break;
        case VMIA_GPU_CMD_DRAW_INDEXED:
            if (hdr.size >= sizeof(VmiaGpuCmdDrawIndexed)) {
                VmiaGpuCmdDrawIndexed di;
                memcpy(&di, cmd, sizeof(di));
                di.index_buffer = srv_handle(gctx, di.index_buffer, VMIA_GPU_OBJ_BUFFER);
                memcpy(cmd, &di, sizeof(di));
            }
            break;
        case VMIA_GPU_CMD_DRAW_INDIRECT:
            if (hdr.size >= sizeof(VmiaGpuCmdDrawIndirect)) {
                VmiaGpuCmdDrawIndirect di;
                memcpy(&di, cmd, sizeof(di));
                di.indirect_buffer = srv_handle(gctx, di.indirect_buffer, VMIA_GPU_OBJ_BUFFER);
                memcpy(cmd, &di, sizeof(di));
            }
            break;
        case VMIA_GPU_CMD_DRAW_INDEXED_INDIRECT:
            if (hdr.size >= sizeof(VmiaGpuCmdDrawIndexedIndirect)) {
                VmiaGpuCmdDrawIndexedIndirect di;
                memcpy(&di, cmd, sizeof(di));
                di.index_buffer = srv_handle(gctx, di.index_buffer, VMIA_GPU_OBJ_BUFFER);
                di.indirect_buffer = srv_handle(gctx, di.indirect_buffer, VMIA_GPU_OBJ_BUFFER);
                memcpy(cmd, &di, sizeof(di));
            }
            break;
        case VMIA_GPU_CMD_BLIT_COPY_BUF_TO_BUF:
            if (hdr.size >= sizeof(VmiaGpuCmdBlitCopyBuf)) {
                VmiaGpuCmdBlitCopyBuf bc;
                memcpy(&bc, cmd, sizeof(bc));
                bc.src_buffer = srv_handle(gctx, bc.src_buffer, VMIA_GPU_OBJ_BUFFER);
                bc.dst_buffer = srv_handle(gctx, bc.dst_buffer, VMIA_GPU_OBJ_BUFFER);
                memcpy(cmd, &bc, sizeof(bc));
            }
            break;
        case VMIA_GPU_CMD_BLIT_FILL_BUF:
            if (hdr.size >= sizeof(VmiaGpuCmdBlitFillBuf)) {
                VmiaGpuCmdBlitFillBuf bf;
                memcpy(&bf, cmd, sizeof(bf));
                bf.buffer = srv_handle(gctx, bf.buffer, VMIA_GPU_OBJ_BUFFER);
                memcpy(cmd, &bf, sizeof(bf));
            }
            break;
        case VMIA_GPU_CMD_BLIT_COPY_TEX_TO_TEX:
            if (hdr.size >= sizeof(VmiaGpuCmdBlitCopyTex)) {
                VmiaGpuCmdBlitCopyTex bt;
                memcpy(&bt, cmd, sizeof(bt));
                bt.src_texture = srv_handle(gctx, bt.src_texture, VMIA_GPU_OBJ_TEXTURE);
                bt.dst_texture = srv_handle(gctx, bt.dst_texture, VMIA_GPU_OBJ_TEXTURE);
                memcpy(cmd, &bt, sizeof(bt));
            }
            break;
        case VMIA_GPU_CMD_BLIT_COPY_BUF_TO_TEX:
        case VMIA_GPU_CMD_BLIT_COPY_TEX_TO_BUF:
            if (hdr.size >= sizeof(VmiaGpuCmdBlitBufTex)) {
                VmiaGpuCmdBlitBufTex bt;
                memcpy(&bt, cmd, sizeof(bt));
                bt.buffer = srv_handle(gctx, bt.buffer, VMIA_GPU_OBJ_BUFFER);
                bt.texture = srv_handle(gctx, bt.texture, VMIA_GPU_OBJ_TEXTURE);
                memcpy(cmd, &bt, sizeof(bt));
            }
            break;
        case VMIA_GPU_CMD_BLIT_GENERATE_MIPMAPS:
            if (hdr.size >= sizeof(VmiaGpuCmdHandle)) {
                VmiaGpuCmdHandle ch;
                memcpy(&ch, cmd, sizeof(ch));
                ch.handle = srv_handle(gctx, ch.handle, VMIA_GPU_OBJ_TEXTURE);
                memcpy(cmd, &ch, sizeof(ch));
            }
            break;
        case VMIA_GPU_CMD_DISPATCH_THREADGROUPS_INDIRECT:
            if (hdr.size >= sizeof(VmiaGpuCmdDispatchIndirect)) {
                VmiaGpuCmdDispatchIndirect di;
                memcpy(&di, cmd, sizeof(di));
                di.indirect_buffer = srv_handle(gctx, di.indirect_buffer, VMIA_GPU_OBJ_BUFFER);
                memcpy(cmd, &di, sizeof(di));
            }
            break;
        case VMIA_GPU_CMD_SET_STAGE_IN_REGION_INDIRECT:
            if (hdr.size >= sizeof(VmiaGpuCmdStageInIndirect)) {
                VmiaGpuCmdStageInIndirect si;
                memcpy(&si, cmd, sizeof(si));
                si.indirect_buffer = srv_handle(gctx, si.indirect_buffer, VMIA_GPU_OBJ_BUFFER);
                memcpy(cmd, &si, sizeof(si));
            }
            break;
        case VMIA_GPU_CMD_UPDATE_FENCE:
        case VMIA_GPU_CMD_WAIT_FENCE:
            if (hdr.size >= sizeof(VmiaGpuCmdFenceOp)) {
                VmiaGpuCmdFenceOp fo;
                memcpy(&fo, cmd, sizeof(fo));
                fo.fence = srv_handle(gctx, fo.fence, VMIA_GPU_OBJ_FENCE);
                memcpy(cmd, &fo, sizeof(fo));
            }
            break;
        default:
            break;
        }
        off += hdr.size;
    }
}

static void sync_shadow_bufs(GpuProxyCtx *pctx) {
    for (size_t i = 0; i < PROXY_MAX_SHADOW_BUFS; ++i) {
        ProxyShadowBuf sb = pctx->shadow_bufs[i];
        if (!sb.srv_handle || !sb.host_va || !sb.length) continue;
        GpuIpcReq wreq = {
            .magic = GPU_IPC_MAGIC,
            .op = GPU_IPC_WRITE_BUFFER,
            .payload_len = (uint32_t)sb.length,
            .arg0 = sb.srv_handle,
        };
        GpuIpcResp wresp = {0};
        proxy_rpc(pctx, &wreq, sb.host_va, -1, &wresp, NULL, 0, NULL);
    }
}

static int proxy_submit(void *vctx, const KernelGpuContext *gctx,
                        const void *cmd_bytes, size_t cmd_len, uint64_t *fence_out) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx) return -1;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.submit(pctx->direct_ctx, gctx, cmd_bytes, cmd_len, fence_out);
    sync_shadow_bufs(pctx);
    uint8_t *copy = NULL;
    if (cmd_bytes && cmd_len > 0) {
        copy = malloc(cmd_len);
        if (!copy) return -1;
        memcpy(copy, cmd_bytes, cmd_len);
        translate_cmd_stream(gctx, copy, cmd_len);
    }
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_SUBMIT,
        .payload_len = (uint32_t)cmd_len,
    };
    GpuIpcResp resp = {0};
    int err = proxy_rpc(pctx, &req, copy, -1, &resp, NULL, 0, NULL);
    free(copy);
    if (!err && fence_out) *fence_out = resp.res0;
    return err;
}

static int proxy_wait_fence(void *vctx, uint64_t fence) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx) return -1;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.wait_fence(pctx->direct_ctx, fence);
    GpuIpcReq req = {.magic = GPU_IPC_MAGIC, .op = GPU_IPC_WAIT_FENCE, .arg0 = fence};
    GpuIpcResp resp = {0};
    return proxy_rpc(pctx, &req, NULL, -1, &resp, NULL, 0, NULL);
}

static int proxy_texture_upload(void *vctx, void *tex_obj, const VmiaGpuTexUploadDesc *desc, const void *pixels) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !tex_obj || !desc || !pixels) return -1;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.texture_upload(pctx->direct_ctx, tex_obj, desc, pixels);
    size_t total = sizeof(*desc) + (size_t)desc->pixels_size;
    if (total > GPU_IPC_MAX_PAYLOAD) return -1;
    uint8_t *buf = malloc(total);
    if (!buf) return -1;
    VmiaGpuTexUploadDesc td = *desc;
    td.texture = (uint32_t)(uintptr_t)tex_obj;
    memcpy(buf, &td, sizeof(td));
    memcpy(buf + sizeof(td), pixels, (size_t)desc->pixels_size);
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_UPLOAD_TEXTURE,
        .payload_len = (uint32_t)total,
    };
    GpuIpcResp resp = {0};
    int err = proxy_rpc(pctx, &req, buf, -1, &resp, NULL, 0, NULL);
    free(buf);
    return err;
}

static int proxy_texture_read(void *vctx, void *tex_obj, const VmiaGpuTexUploadDesc *desc, void *out_pixels) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !tex_obj || !desc || !out_pixels || !desc->pixels_size) return -1;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.texture_read(pctx->direct_ctx, tex_obj, desc, out_pixels);
    if (desc->pixels_size > GPU_IPC_MAX_PAYLOAD) return -1;
    VmiaGpuTexUploadDesc td = *desc;
    td.texture = (uint32_t)(uintptr_t)tex_obj;
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_READ_TEXTURE,
        .payload_len = sizeof(td),
    };
    GpuIpcResp resp = {0};
    return proxy_rpc(pctx, &req, &td, -1, &resp, out_pixels, (size_t)desc->pixels_size, NULL);
}

const KernelGpuBackend darwin_host_gpu_proxy_backend = {
    .name = "darwin-metal-proxy",
    .context_create = proxy_context_create,
    .context_destroy = proxy_context_destroy,
    .get_caps = proxy_get_caps,
    .buffer_create = proxy_buffer_create,
    .buffer_create_shared = proxy_buffer_create_shared,
    .texture_create = proxy_texture_create,
    .texture_create_shared = proxy_texture_create_shared,
    .library_create = proxy_library_create,
    .get_function_type = proxy_get_function_type,
    .function_create = proxy_function_create,
    .render_pipeline_create = proxy_render_pipeline_create,
    .compute_pipeline_create = proxy_compute_pipeline_create,
    .sampler_create = proxy_sampler_create,
    .depth_stencil_create = proxy_depth_stencil_create,
    .fence_create = proxy_fence_create,
    .object_destroy = proxy_object_destroy,
    .submit = proxy_submit,
    .wait_fence = proxy_wait_fence,
    .texture_upload = proxy_texture_upload,
    .texture_read = proxy_texture_read,
};
