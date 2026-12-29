#include "gpu_ipc.h"
#include "gpu_metal.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct {
    void *ptr;
    size_t size;
} ServerBacking;

static int send_all_fd2(int sock, const void *buf1, size_t len1, const void *buf2, size_t len2, int fd) {
    size_t total = len1 + len2;
    size_t sent = 0;
    while (sent < total) {
        struct iovec iov[2];
        int iovcnt = 0;
        if (sent < len1) {
            iov[iovcnt].iov_base = (void *)((const uint8_t *)buf1 + sent);
            iov[iovcnt].iov_len = len1 - sent;
            ++iovcnt;
            if (len2 > 0) {
                iov[iovcnt].iov_base = (void *)buf2;
                iov[iovcnt].iov_len = len2;
                ++iovcnt;
            }
        } else {
            size_t off2 = sent - len1;
            iov[iovcnt].iov_base = (void *)((const uint8_t *)buf2 + off2);
            iov[iovcnt].iov_len = len2 - off2;
            ++iovcnt;
        }
        struct msghdr msg = {0};
        msg.msg_iov = iov;
        msg.msg_iovlen = iovcnt;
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

static int server_ensure_backings(ServerBacking **backings, uint32_t *cap, uint32_t needed) {
    if (!backings || !cap) return -1;
    if (*backings && needed <= *cap) return 0;
    uint32_t new_cap = *cap ? *cap : VMIA_GPU_INIT_HANDLES;
    while (new_cap < needed && new_cap < VMIA_GPU_MAX_HANDLES) {
        new_cap = (new_cap <= VMIA_GPU_MAX_HANDLES / 2u) ? (new_cap * 2u) : VMIA_GPU_MAX_HANDLES;
    }
    if (new_cap < needed || new_cap > VMIA_GPU_MAX_HANDLES) return -1;
    ServerBacking *grown = realloc(*backings, (size_t)new_cap * sizeof(ServerBacking));
    if (!grown) return -1;
    memset(grown + *cap, 0, (size_t)(new_cap - *cap) * sizeof(ServerBacking));
    *backings = grown;
    *cap = new_cap;
    return 0;
}

static uint32_t server_alloc_handle(KernelGpuContext *gctx, uint32_t kind, uint64_t size, void *bobj) {
    if (!gctx->objects) {
        gctx->objects = calloc(VMIA_GPU_INIT_HANDLES, sizeof(KernelGpuObject));
        if (!gctx->objects) return 0;
        gctx->capacity = VMIA_GPU_INIT_HANDLES;
        gctx->next_handle = 1;
    }
    uint32_t start = gctx->next_handle;
    if (start == 0 || start >= gctx->capacity) start = 1;
    for (uint32_t n = 0; n < gctx->capacity - 1; ++n) {
        uint32_t i = start + n;
        if (i >= gctx->capacity) i -= (gctx->capacity - 1);
        if (gctx->objects[i].kind == VMIA_GPU_OBJ_NONE) {
            gctx->objects[i] = (KernelGpuObject){
                .kind = kind,
                .size = size,
                .backend_obj = bobj,
            };
            gctx->next_handle = (i + 1 < gctx->capacity) ? (i + 1) : 1;
            return i;
        }
    }
    if (gctx->capacity < VMIA_GPU_MAX_HANDLES) {
        uint32_t old_cap = gctx->capacity;
        uint32_t new_cap = (old_cap <= VMIA_GPU_MAX_HANDLES / 2u) ? (old_cap * 2u) : VMIA_GPU_MAX_HANDLES;
        KernelGpuObject *grown = realloc(gctx->objects, (size_t)new_cap * sizeof(KernelGpuObject));
        if (grown) {
            memset(grown + old_cap, 0, (size_t)(new_cap - old_cap) * sizeof(KernelGpuObject));
            gctx->objects = grown;
            gctx->capacity = new_cap;
            gctx->objects[old_cap] = (KernelGpuObject){
                .kind = kind,
                .size = size,
                .backend_obj = bobj,
            };
            gctx->next_handle = (old_cap + 1 < gctx->capacity) ? (old_cap + 1) : 1;
            return old_cap;
        }
    }
    return 0;
}

static uint32_t gpu_shm_seq = 0;

static int create_shared_backing(uint64_t length, int *out_fd, void **out_ptr, size_t *out_size) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    if (!page) page = 16384;
    size_t aligned = ((size_t)length + page - 1) & ~(page - 1);
    if (!aligned) aligned = page;
    // Prefer anonymous POSIX shm (pure Mach pshm, ~100x faster than APFS mkstemp+unlink).
    // macOS PSHMNAMLEN is 31 chars including leading '/'.
    int fd = -1;
    unsigned pid = (unsigned)getpid() & 0xfffffu;
    for (int attempt = 0; attempt < 4 && fd < 0; ++attempt) {
        uint32_t seq = __atomic_add_fetch(&gpu_shm_seq, 1, __ATOMIC_RELAXED);
        char name[32];
        snprintf(name, sizeof(name), "/vg-%x-%x", pid, seq);
        fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            shm_unlink(name);
            break;
        }
        if (errno != EEXIST) break;
    }
    if (fd < 0) {
        char tmpl[] = "/tmp/vmia-gpu-XXXXXX";
        fd = mkstemp(tmpl);
        if (fd < 0) return -1;
        unlink(tmpl);
    }
    if (ftruncate(fd, (off_t)aligned) != 0) {
        close(fd);
        return -1;
    }
    void *ptr = mmap(NULL, aligned, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        close(fd);
        return -1;
    }
    *out_fd = fd;
    *out_ptr = ptr;
    *out_size = aligned;
    return 0;
}

static void *gpu_server_thread(void *arg) {
    int sock = (int)(intptr_t)arg;
    KernelGpuContext gctx;
    kernel_gpu_context_init(&gctx, &darwin_host_metal_backend);
    uint32_t backings_cap = 0;
    ServerBacking *backings = NULL;
    if (gctx.backend_ctx) (void)server_ensure_backings(&backings, &backings_cap, VMIA_GPU_INIT_HANDLES);
    if (!backings) {
        // Never advertise default capabilities without a usable device and queue.
        kernel_gpu_context_destroy(&gctx);
        close(sock);
        return NULL;
    }

    int fence_shm_fd = -1;
    size_t fence_shm_size = 0;
    int fence_notify_rfd = -1;
    {
        void *fshm_ptr = NULL;
        int fpipe[2] = {-1, -1};
        if (create_shared_backing(sizeof(GpuFenceShm), &fence_shm_fd, &fshm_ptr, &fence_shm_size) == 0 &&
            pipe(fpipe) == 0) {
            fcntl(fpipe[0], F_SETFD, FD_CLOEXEC);
            fcntl(fpipe[1], F_SETFD, FD_CLOEXEC);
            fcntl(fpipe[0], F_SETFL, O_NONBLOCK);
            fcntl(fpipe[1], F_SETFL, O_NONBLOCK);
            darwin_host_metal_set_fence_shm(gctx.backend_ctx, fshm_ptr, fence_shm_size, fpipe[1]);
            fence_notify_rfd = fpipe[0];
        } else {
            if (fpipe[0] >= 0) close(fpipe[0]);
            if (fpipe[1] >= 0) close(fpipe[1]);
            if (fshm_ptr && fence_shm_size) munmap(fshm_ptr, fence_shm_size);
            if (fence_shm_fd >= 0) { close(fence_shm_fd); fence_shm_fd = -1; }
            fence_shm_size = 0;
        }
    }

    size_t scratch_cap = 65536u;
    uint8_t *scratch_payload = malloc(scratch_cap);
    if (!scratch_payload) scratch_cap = 0;

    for (;;) {
        GpuIpcReq req;
        int in_fd = -1;
        // Read exact request framing so pipelined GPU_IPC_FLAG_NOREPLY messages never coalesce
        // across request boundaries or misattribute SCM_RIGHTS descriptors.
        if (recv_all_fd(sock, &req, sizeof(req), &in_fd) != 0) break;
        if (req.magic != GPU_IPC_MAGIC || req.payload_len > GPU_IPC_MAX_PAYLOAD) {
            if (in_fd >= 0) close(in_fd);
            break;
        }
        uint8_t *payload = NULL;
        int payload_owned = 0;
        if (req.payload_len > 0) {
            if (req.payload_len <= 1024u * 1024u) {
                if (req.payload_len > scratch_cap) {
                    size_t cap = req.payload_len < 65536u ? 65536u : req.payload_len;
                    uint8_t *nb = realloc(scratch_payload, cap);
                    if (!nb) {
                        if (in_fd >= 0) close(in_fd);
                        break;
                    }
                    scratch_payload = nb;
                    scratch_cap = cap;
                }
                payload = scratch_payload;
            } else {
                payload = malloc(req.payload_len);
                if (!payload) {
                    if (in_fd >= 0) close(in_fd);
                    break;
                }
                payload_owned = 1;
            }
            if (recv_all_fd(sock, payload, req.payload_len, NULL) != 0) {
                if (payload_owned) free(payload);
                if (in_fd >= 0) close(in_fd);
                break;
            }
        }

        GpuIpcResp resp = {.magic = GPU_IPC_MAGIC, .status = -1};
        int out_fd = -1;
        uint8_t out_buf[sizeof(VmiaGpuCaps)];
        uint8_t *dyn_out = NULL;
        size_t out_len = 0;

        const KernelGpuBackend *be = gctx.backend;
        void *bctx = gctx.backend_ctx;

        switch (req.op) {
        case GPU_IPC_GET_CAPS: {
            VmiaGpuCaps caps;
            // Use the same virtual device limits as a standalone worker.
            size_t size = sizeof(caps);
            if (kernel_gpu_dispatch(&gctx, VMIA_GPU_OP_GET_CAPS, NULL, NULL, 0, NULL, 0,
                                    NULL, NULL, &caps, &size) || size != sizeof(caps)) break;
            caps.registry_id = UINT64_C(0x100000100);
            memcpy(out_buf, &caps, sizeof(caps));
            out_len = sizeof(caps);
            resp.status = 0;
            resp.payload_len = (uint32_t)out_len;
            if (fence_shm_fd >= 0) {
                resp.res0 = fence_shm_size;
                out_fd = fence_shm_fd;
                fence_shm_fd = -1;
            }
            break;
        }
        case GPU_IPC_GET_FENCE_PIPE: {
            if (fence_notify_rfd >= 0) {
                resp.status = 0;
                out_fd = fence_notify_rfd;
                fence_notify_rfd = -1;
            }
            break;
        }
        case GPU_IPC_CREATE_BUFFER_SHARED: {
            uint64_t length = req.arg0;
            uint32_t options = (uint32_t)req.arg1;
            int fd = -1;
            void *ptr = NULL;
            size_t mapped = 0;
            if (be && be->buffer_create && bctx && backings &&
                create_shared_backing(length, &fd, &ptr, &mapped) == 0) {
                void *bobj = be->buffer_create(bctx, ptr, length, options);
                uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_BUFFER, length, bobj) : 0;
                if (h && server_ensure_backings(&backings, &backings_cap, h + 1u) == 0) {
                    backings[h] = (ServerBacking){.ptr = ptr, .size = mapped};
                    resp.status = 0;
                    resp.res0 = h;
                    resp.res1 = mapped;
                    out_fd = fd;
                } else {
                    if (bobj && be->object_destroy) be->object_destroy(bctx, VMIA_GPU_OBJ_BUFFER, bobj);
                    munmap(ptr, mapped);
                    close(fd);
                }
            }
            break;
        }
        case GPU_IPC_CREATE_BUFFER_MEM: {
            uint64_t length = req.arg0;
            uint32_t options = (uint32_t)req.arg1;
            if (be && be->buffer_create && bctx) {
                void *bobj = be->buffer_create(bctx, NULL, length, options);
                uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_BUFFER, length, bobj) : 0;
                if (h) {
                    resp.status = 0;
                    resp.res0 = h;
                } else if (bobj && be->object_destroy) {
                    be->object_destroy(bctx, VMIA_GPU_OBJ_BUFFER, bobj);
                }
            }
            break;
        }
        case GPU_IPC_CREATE_TEXTURE_SHARED: {
            if (payload && req.payload_len >= sizeof(VmiaGpuTextureDesc) && in_fd >= 0 &&
                be && be->texture_create && bctx && backings) {
                VmiaGpuTextureDesc desc;
                memcpy(&desc, payload, sizeof(desc));
                uint64_t fd_offset = req.arg0;
                uint64_t fd_total = req.arg1;
                if (fd_total > fd_offset && fd_total <= UINT64_C(512) * 1024 * 1024) {
                    void *ptr = mmap(NULL, (size_t)fd_total, PROT_READ | PROT_WRITE, MAP_SHARED, in_fd, 0);
                    if (ptr != MAP_FAILED) {
                        void *bobj = be->texture_create(bctx, &gctx, &desc, (uint8_t *)ptr + fd_offset);
                        uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_TEXTURE, desc.pixels_size, bobj) : 0;
                        if (h && server_ensure_backings(&backings, &backings_cap, h + 1u) == 0) {
                            backings[h] = (ServerBacking){.ptr = ptr, .size = (size_t)fd_total};
                            resp.status = 0;
                            resp.res0 = h;
                        } else {
                            if (bobj && be->object_destroy) be->object_destroy(bctx, VMIA_GPU_OBJ_TEXTURE, bobj);
                            munmap(ptr, (size_t)fd_total);
                        }
                    }
                }
            }
            break;
        }
        case GPU_IPC_CREATE_TEXTURE_MEM: {
            if (payload && req.payload_len >= sizeof(VmiaGpuTextureDesc) && be && be->texture_create && bctx) {
                VmiaGpuTextureDesc desc;
                memcpy(&desc, payload, sizeof(desc));
                void *bobj = be->texture_create(bctx, &gctx, &desc, NULL);
                uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_TEXTURE, desc.pixels_size, bobj) : 0;
                if (h) {
                    resp.status = 0;
                    resp.res0 = h;
                } else if (bobj && be->object_destroy) {
                    be->object_destroy(bctx, VMIA_GPU_OBJ_TEXTURE, bobj);
                }
            }
            break;
        }
        case GPU_IPC_CREATE_LIBRARY: {
            if (payload && req.payload_len > 0 && be && bctx) {
                void *bobj = NULL;
                if (be->library_create_opts)
                    bobj = be->library_create_opts(bctx, payload, req.payload_len, req.arg0 != 0,
                                                   (uint32_t)req.arg1, (uint32_t)req.arg2);
                else if (be->library_create)
                    bobj = be->library_create(bctx, payload, req.payload_len, req.arg0 != 0);
                uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_LIBRARY, req.payload_len, bobj) : 0;
                if (h) {
                    resp.status = 0;
                    resp.res0 = h;
                } else if (bobj && be->object_destroy) {
                    be->object_destroy(bctx, VMIA_GPU_OBJ_LIBRARY, bobj);
                }
            }
            break;
        }
        case GPU_IPC_CREATE_STITCHED_LIBRARY: {
            if (payload && req.payload_len >= sizeof(VmiaGpuStitchedHeader) && be && be->stitched_library_create && bctx) {
                void *bobj = be->stitched_library_create(bctx, &gctx, payload, req.payload_len);
                uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_LIBRARY, req.payload_len, bobj) : 0;
                if (h) {
                    resp.status = 0;
                    resp.res0 = h;
                } else if (bobj && be->object_destroy) {
                    be->object_destroy(bctx, VMIA_GPU_OBJ_LIBRARY, bobj);
                }
            }
            break;
        }
        case GPU_IPC_GET_FUNCTION_TYPE: {
            void *lib = kernel_gpu_lookup(&gctx, (uint32_t)req.arg0, VMIA_GPU_OBJ_LIBRARY);
            if (lib && payload && req.payload_len > 0 && be && be->get_function_type && bctx) {
                char name[VMIA_GPU_NAME_MAX];
                size_t n = req.payload_len < sizeof(name) - 1 ? req.payload_len : sizeof(name) - 1;
                memcpy(name, payload, n);
                name[n] = '\0';
                resp.res0 = be->get_function_type(bctx, lib, name);
                resp.status = 0;
            }
            break;
        }
        case GPU_IPC_CREATE_FUNCTION: {
            if (payload && req.payload_len >= sizeof(VmiaGpuFunctionDesc) && be && be->function_create && bctx) {
                uint32_t ftype = 0;
                void *bobj = be->function_create(bctx, &gctx, (const VmiaGpuFunctionDesc *)payload,
                                                 req.payload_len, &ftype);
                uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_FUNCTION, 0, bobj) : 0;
                if (h) {
                    resp.status = 0;
                    resp.res0 = h;
                    resp.res1 = ftype;
                } else if (bobj && be->object_destroy) {
                    be->object_destroy(bctx, VMIA_GPU_OBJ_FUNCTION, bobj);
                }
            }
            break;
        }
        case GPU_IPC_CREATE_RENDER_PIPELINE: {
            if (payload && req.payload_len >= sizeof(VmiaGpuRenderPipelineDesc) &&
                be && be->render_pipeline_create && bctx) {
                VmiaGpuRenderPipelineDesc desc;
                memcpy(&desc, payload, sizeof(desc));
                desc.vertex_function[VMIA_GPU_NAME_MAX - 1] = '\0';
                desc.fragment_function[VMIA_GPU_NAME_MAX - 1] = '\0';
                void *bobj = be->render_pipeline_create(bctx, &gctx, &desc);
                uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_RENDER_PIPELINE, 0, bobj) : 0;
                if (h) {
                    resp.status = 0;
                    resp.res0 = h;
                } else if (bobj && be->object_destroy) {
                    be->object_destroy(bctx, VMIA_GPU_OBJ_RENDER_PIPELINE, bobj);
                }
            }
            break;
        }
        case GPU_IPC_CREATE_COMPUTE_PIPELINE: {
            if (payload && req.payload_len >= sizeof(VmiaGpuComputePipelineDesc) &&
                be && be->compute_pipeline_create && bctx) {
                VmiaGpuComputePipelineDesc desc;
                memcpy(&desc, payload, sizeof(desc));
                desc.function_name[VMIA_GPU_NAME_MAX - 1] = '\0';
                void *bobj = be->compute_pipeline_create(bctx, &gctx, &desc);
                uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_COMPUTE_PIPELINE, 0, bobj) : 0;
                if (h) {
                    resp.status = 0;
                    resp.res0 = h;
                } else if (bobj && be->object_destroy) {
                    be->object_destroy(bctx, VMIA_GPU_OBJ_COMPUTE_PIPELINE, bobj);
                }
            }
            break;
        }
        case GPU_IPC_CREATE_SAMPLER: {
            if (payload && req.payload_len >= sizeof(VmiaGpuSamplerDesc) && be && be->sampler_create && bctx) {
                VmiaGpuSamplerDesc desc;
                memcpy(&desc, payload, sizeof(desc));
                void *bobj = be->sampler_create(bctx, &desc);
                uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_SAMPLER, 0, bobj) : 0;
                if (h) {
                    resp.status = 0;
                    resp.res0 = h;
                } else if (bobj && be->object_destroy) {
                    be->object_destroy(bctx, VMIA_GPU_OBJ_SAMPLER, bobj);
                }
            }
            break;
        }
        case GPU_IPC_CREATE_DEPTH_STENCIL: {
            if (payload && req.payload_len >= sizeof(VmiaGpuDepthStencilDesc) &&
                be && be->depth_stencil_create && bctx) {
                VmiaGpuDepthStencilDesc desc;
                memcpy(&desc, payload, sizeof(desc));
                void *bobj = be->depth_stencil_create(bctx, &desc);
                uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_DEPTH_STENCIL, 0, bobj) : 0;
                if (h) {
                    resp.status = 0;
                    resp.res0 = h;
                } else if (bobj && be->object_destroy) {
                    be->object_destroy(bctx, VMIA_GPU_OBJ_DEPTH_STENCIL, bobj);
                }
            }
            break;
        }
        case GPU_IPC_DESTROY_OBJECT: {
            uint64_t h = req.arg0;
            if (gctx.objects && h > 0 && h < gctx.capacity) {
                KernelGpuObject *obj = &gctx.objects[h];
                if (obj->kind != VMIA_GPU_OBJ_NONE) {
                    if (obj->backend_obj && be && be->object_destroy && bctx)
                        be->object_destroy(bctx, obj->kind, obj->backend_obj);
                    *obj = (KernelGpuObject){0};
                }
                if (backings && h < backings_cap && backings[h].ptr) {
                    munmap(backings[h].ptr, backings[h].size);
                    backings[h] = (ServerBacking){0};
                }
            }
            resp.status = 0;
            break;
        }
        case GPU_IPC_SUBMIT: {
            uint64_t fence = req.arg0 ? req.arg0 : gctx.next_fence++;
            if (fence >= gctx.next_fence) gctx.next_fence = fence + 1;
            if (be && be->submit && bctx) {
                resp.status = be->submit(bctx, &gctx, payload, req.payload_len, &fence);
                if (resp.status != 0) darwin_host_metal_signal_fence(bctx, fence);
                resp.res0 = fence;
                resp.res1 = (resp.status == 0 && darwin_host_metal_is_idle(bctx)) ? 1 : 0;
            } else {
                darwin_host_metal_signal_fence(bctx, fence);
                resp.status = 0;
                resp.res0 = fence;
                resp.res1 = 1;
            }
            break;
        }
        case GPU_IPC_WAIT_FENCE: {
            if (be && be->wait_fence && bctx)
                resp.status = be->wait_fence(bctx, req.arg0);
            else
                resp.status = 0;
            break;
        }
        case GPU_IPC_WRITE_BUFFER: {
            void *bobj = kernel_gpu_lookup(&gctx, (uint32_t)req.arg0, VMIA_GPU_OBJ_BUFFER);
            if (bobj && payload && req.payload_len > 0)
                resp.status = darwin_host_metal_write_buffer(bobj, payload, req.payload_len);
            break;
        }
        case GPU_IPC_READ_BUFFER: {
            void *bobj = kernel_gpu_lookup(&gctx, (uint32_t)req.arg0, VMIA_GPU_OBJ_BUFFER);
            size_t want = (size_t)req.arg1;
            if (bobj && want > 0 && want <= UINT64_C(64) * 1024 * 1024) {
                dyn_out = malloc(want);
                if (dyn_out) {
                    size_t got = 0;
                    if (darwin_host_metal_read_buffer(bobj, dyn_out, want, &got) == 0 && got > 0) {
                        resp.status = 0;
                        resp.payload_len = (uint32_t)got;
                        out_len = got;
                    } else {
                        free(dyn_out);
                        dyn_out = NULL;
                    }
                }
            }
            break;
        }
        case GPU_IPC_UPLOAD_TEXTURE: {
            if (payload && req.payload_len > sizeof(VmiaGpuTexUploadDesc) &&
                be && be->texture_upload && bctx) {
                VmiaGpuTexUploadDesc desc;
                memcpy(&desc, payload, sizeof(desc));
                void *tobj = kernel_gpu_lookup(&gctx, desc.texture, VMIA_GPU_OBJ_TEXTURE);
                if (tobj)
                    resp.status = be->texture_upload(bctx, tobj, &desc, payload + sizeof(desc));
            }
            break;
        }
        case GPU_IPC_CREATE_FENCE: {
            if (be && be->fence_create && bctx) {
                void *bobj = be->fence_create(bctx);
                uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_FENCE, 0, bobj) : 0;
                if (h) {
                    resp.status = 0;
                    resp.res0 = h;
                } else if (bobj && be->object_destroy) {
                    be->object_destroy(bctx, VMIA_GPU_OBJ_FENCE, bobj);
                }
            }
            break;
        }
        case GPU_IPC_READ_TEXTURE: {
            if (payload && req.payload_len >= sizeof(VmiaGpuTexUploadDesc) &&
                be && be->texture_read && bctx) {
                VmiaGpuTexUploadDesc desc;
                memcpy(&desc, payload, sizeof(desc));
                void *tobj = kernel_gpu_lookup(&gctx, desc.texture, VMIA_GPU_OBJ_TEXTURE);
                if (tobj && desc.pixels_size > 0 && desc.pixels_size <= UINT64_C(64) * 1024 * 1024) {
                    dyn_out = calloc(1, (size_t)desc.pixels_size);
                    if (dyn_out) {
                        if (be->texture_read(bctx, tobj, &desc, dyn_out) == 0) {
                            resp.status = 0;
                            resp.payload_len = (uint32_t)desc.pixels_size;
                            out_len = (size_t)desc.pixels_size;
                        } else {
                            free(dyn_out);
                            dyn_out = NULL;
                        }
                    }
                }
            }
            break;
        }
        case GPU_IPC_CREATE_TILE_PIPELINE: {
            if (payload && req.payload_len >= sizeof(VmiaGpuTilePipelineDesc) &&
                be && be->tile_pipeline_create && bctx) {
                VmiaGpuTilePipelineDesc desc;
                memcpy(&desc, payload, sizeof(desc));
                desc.tile_function[VMIA_GPU_NAME_MAX - 1] = '\0';
                VmiaGpuPipelineInfo pi = {0};
                void *bobj = be->tile_pipeline_create(bctx, &gctx, &desc, &pi);
                uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_RENDER_PIPELINE, 0, bobj) : 0;
                if (h) {
                    resp.status = 0;
                    resp.res0 = h;
                    memcpy(out_buf, &pi, sizeof(pi));
                    out_len = sizeof(pi);
                    resp.payload_len = (uint32_t)out_len;
                } else if (bobj && be->object_destroy) {
                    be->object_destroy(bctx, VMIA_GPU_OBJ_RENDER_PIPELINE, bobj);
                }
            }
            break;
        }
        case GPU_IPC_GET_PIPELINE_INFO: {
            void *pobj = kernel_gpu_lookup(&gctx, (uint32_t)req.arg0, (uint32_t)req.arg1);
            if (pobj && be && be->pipeline_get_info && bctx) {
                VmiaGpuPipelineInfo pi = {0};
                be->pipeline_get_info(bctx, (uint32_t)req.arg1, pobj, &pi);
                memcpy(out_buf, &pi, sizeof(pi));
                out_len = sizeof(pi);
                resp.status = 0;
                resp.payload_len = (uint32_t)out_len;
            }
            break;
        }
        case GPU_IPC_CREATE_EVENT: {
            if (be && be->event_create && bctx) {
                void *bobj = be->event_create(bctx, req.arg0 != 0);
                uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_EVENT, 0, bobj) : 0;
                if (h) {
                    resp.status = 0;
                    resp.res0 = h;
                } else if (bobj && be->object_destroy) {
                    be->object_destroy(bctx, VMIA_GPU_OBJ_EVENT, bobj);
                }
            }
            break;
        }
        case GPU_IPC_EVENT_OP: {
            void *eobj = kernel_gpu_lookup(&gctx, (uint32_t)req.arg0, VMIA_GPU_OBJ_EVENT);
            if (eobj && be && be->event_op && bctx) {
                uint64_t oval = 0;
                if (be->event_op(bctx, eobj, req.flags, req.arg1, req.arg2, &oval) == 0) {
                    resp.status = 0;
                    resp.res0 = oval;
                }
            }
            break;
        }
        case GPU_IPC_GET_LIBRARY_FUNCTIONS: {
            void *lobj = kernel_gpu_lookup(&gctx, (uint32_t)req.arg0, VMIA_GPU_OBJ_LIBRARY);
            size_t cap = req.arg1 > 0 && req.arg1 <= 1024u * 1024u ? (size_t)req.arg1 : 65536u;
            if (lobj && be && be->library_get_functions && bctx) {
                dyn_out = malloc(cap);
                if (dyn_out) {
                    size_t written = 0;
                    if (be->library_get_functions(bctx, lobj, (char *)dyn_out, cap, &written) == 0) {
                        resp.status = 0;
                        resp.payload_len = (uint32_t)written;
                        out_len = written;
                    } else {
                        free(dyn_out);
                        dyn_out = NULL;
                    }
                }
            }
            break;
        }
        case GPU_IPC_CREATE_VFT: {
            if (be && be->vft_create && bctx) {
                void *bobj = be->vft_create(bctx, &gctx, (uint32_t)req.arg0, (uint32_t)req.arg1, (uint32_t)req.arg2);
                uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_VISIBLE_FUNC_TABLE, 0, bobj) : 0;
                if (h) {
                    resp.status = 0;
                    resp.res0 = h;
                } else if (bobj && be->object_destroy) {
                    be->object_destroy(bctx, VMIA_GPU_OBJ_VISIBLE_FUNC_TABLE, bobj);
                }
            }
            break;
        }
        case GPU_IPC_GET_FUNC_HANDLE: {
            if (be && be->func_handle_get && bctx) {
                void *bobj = be->func_handle_get(bctx, &gctx, (uint32_t)req.arg0, (uint32_t)req.arg1, (uint32_t)req.arg2);
                uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_FUNC_HANDLE, 0, bobj) : 0;
                if (h) {
                    resp.status = 0;
                    resp.res0 = h;
                } else if (bobj && be->object_destroy) {
                    be->object_destroy(bctx, VMIA_GPU_OBJ_FUNC_HANDLE, bobj);
                }
            }
            break;
        }
        case GPU_IPC_SET_VFT_FUNC: {
            if (be && be->vft_set_func && bctx)
                resp.status = be->vft_set_func(bctx, &gctx, (uint32_t)req.arg0, (uint32_t)req.arg1, (uint32_t)req.arg2);
            break;
        }
        case GPU_IPC_CREATE_ICB: {
            if (payload && req.payload_len >= sizeof(VmiaGpuIcbDesc) && be && be->icb_create && bctx) {
                VmiaGpuIcbDesc desc;
                memcpy(&desc, payload, sizeof(desc));
                void *bobj = be->icb_create(bctx, &desc);
                uint32_t h = bobj ? server_alloc_handle(&gctx, VMIA_GPU_OBJ_ICB, 0, bobj) : 0;
                if (h) {
                    resp.status = 0;
                    resp.res0 = h;
                } else if (bobj && be->object_destroy) {
                    be->object_destroy(bctx, VMIA_GPU_OBJ_ICB, bobj);
                }
            }
            break;
        }
        default:
            break;
        }

        if (in_fd >= 0) close(in_fd);
        if (payload_owned) free(payload);

        if (req.flags & GPU_IPC_FLAG_NOREPLY) {
            if (out_fd >= 0) close(out_fd);
            free(dyn_out);
            continue;
        }
        int send_err = send_all_fd2(sock, &resp, sizeof(resp),
                                    out_len > 0 ? (dyn_out ? dyn_out : out_buf) : NULL, out_len, out_fd);
        if (out_fd >= 0) close(out_fd);
        free(dyn_out);
        if (send_err != 0) break;
    }

    free(scratch_payload);
    if (fence_shm_fd >= 0) close(fence_shm_fd);
    if (fence_notify_rfd >= 0) close(fence_notify_rfd);
    kernel_gpu_context_destroy(&gctx);
    if (backings) {
        for (uint32_t i = 1; i < backings_cap; ++i) {
            if (backings[i].ptr) munmap(backings[i].ptr, backings[i].size);
        }
        free(backings);
    }
    close(sock);
    return NULL;
}

int darwin_gpu_server_start(int sock_fd) {
    fcntl(sock_fd, F_SETFD, FD_CLOEXEC);
    int one = 1;
    setsockopt(sock_fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    int sockbuf = 1024 * 1024;
    (void)setsockopt(sock_fd, SOL_SOCKET, SO_RCVBUF, &sockbuf, sizeof(sockbuf));
    (void)setsockopt(sock_fd, SOL_SOCKET, SO_SNDBUF, &sockbuf, sizeof(sockbuf));
    pthread_t th;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return -1;
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int err = pthread_create(&th, &attr, gpu_server_thread, (void *)(intptr_t)sock_fd);
    pthread_attr_destroy(&attr);
    return err == 0 ? 0 : -1;
}
