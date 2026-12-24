#include "gpu_ipc.h"
#include "gpu_metal.h"
#include "instance_shared.h"

#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct {
    uint32_t srv_handle;
    void *host_va;
    size_t length;
    uint8_t gpu_writable;
} ProxyShadowBuf;

enum { PROXY_MAX_SHADOW_BUFS = 512 };

typedef struct {
    int sock;              // >= 0: proxied to clean supervisor gpu_server; < 0: direct in-process Metal
    void *direct_ctx;      // used only when sock < 0 (standalone `vmia run`)
    VmiaGpuCaps caps;      // immutable for the lifetime of the supervisor connection
    pthread_mutex_t lock;
    ProxyShadowBuf shadow_bufs[PROXY_MAX_SHADOW_BUFS];
    uint32_t shadow_buf_count;
    uint64_t next_fence;
    uint64_t completed_fence;
    GpuFenceShm *fence_shm;
    size_t fence_shm_size;
    int fence_notify_rfd;
    uint8_t *submit_scratch;
    size_t submit_scratch_cap;
} GpuProxyCtx;

static int send_all_iov(int sock, const void *const *bufs, const size_t *lens, int count, int fd) {
    size_t total = 0;
    for (int i = 0; i < count; ++i) total += lens[i];
    size_t sent = 0;
    while (sent < total) {
        struct iovec iov[3];
        int iovcnt = 0;
        size_t pos = 0;
        for (int i = 0; i < count; ++i) {
            size_t len = lens[i];
            if (!len) continue;
            if (sent < pos + len) {
                size_t skip = sent > pos ? sent - pos : 0;
                iov[iovcnt].iov_base = (void *)((const uint8_t *)bufs[i] + skip);
                iov[iovcnt].iov_len = len - skip;
                ++iovcnt;
            }
            pos += len;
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

static int send_all_fd2(int sock, const void *buf1, size_t len1, const void *buf2, size_t len2, int fd) {
    const void *bufs[2] = {buf1, buf2};
    size_t lens[2] = {len1, len2};
    return send_all_iov(sock, bufs, lens, len2 ? 2 : 1, fd);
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
    if (req->payload_len > 0 && !payload) return -1;
    pthread_mutex_lock(&pctx->lock);
    int err = send_all_fd2(pctx->sock, req, sizeof(*req),
                           (payload && req->payload_len > 0) ? payload : NULL,
                           (payload && req->payload_len > 0) ? req->payload_len : 0, send_fd);
    if (!err) err = recv_all_fd(pctx->sock, resp, sizeof(*resp), out_fd);
    if (!err && resp->magic != GPU_IPC_MAGIC) err = -1;
    if (!err && resp->payload_len > 0) {
        if (!out_buf || resp->payload_len > out_cap) {
            // Drain unread response payload so the stream stays framed.
            uint8_t sink[4096];
            size_t rem = resp->payload_len;
            while (rem > 0) {
                size_t chunk = rem < sizeof(sink) ? rem : sizeof(sink);
                if (recv_all_fd(pctx->sock, sink, chunk, NULL) != 0) break;
                rem -= chunk;
            }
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
    pctx->fence_notify_rfd = -1;
    pctx->next_fence = 1;
    pthread_mutex_init(&pctx->lock, NULL);
    pctx->sock = darwin_instance_gpu_connect();
    if (pctx->sock >= 0) {
        int one = 1;
        int sockbuf = 1024 * 1024;
        (void)setsockopt(pctx->sock, SOL_SOCKET, SO_SNDBUF, &sockbuf, sizeof(sockbuf));
        (void)setsockopt(pctx->sock, SOL_SOCKET, SO_RCVBUF, &sockbuf, sizeof(sockbuf));
        // A successful broker reply only means the server thread started.
        // Complete the device query before IOServiceOpen publishes a client.
        GpuIpcReq req = {.magic = GPU_IPC_MAGIC, .op = GPU_IPC_GET_CAPS};
        GpuIpcResp resp = {0};
        int fshm_fd = -1;
        if (!setsockopt(pctx->sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) &&
            !proxy_rpc(pctx, &req, NULL, -1, &resp, &pctx->caps, sizeof(pctx->caps), &fshm_fd) &&
            resp.payload_len == sizeof(pctx->caps) && pctx->caps.protocol_version == VMIA_GPU_PROTOCOL_VERSION &&
            pctx->caps.max_threads_per_threadgroup && pctx->caps.max_texture_dimension_2d) {
            if (fshm_fd >= 0 && resp.res0 >= sizeof(GpuFenceShm)) {
                void *ptr = mmap(NULL, (size_t)resp.res0, PROT_READ | PROT_WRITE, MAP_SHARED, fshm_fd, 0);
                close(fshm_fd);
                if (ptr != MAP_FAILED) {
                    pctx->fence_shm = (GpuFenceShm *)ptr;
                    pctx->fence_shm_size = (size_t)resp.res0;
                    GpuIpcReq preq = {.magic = GPU_IPC_MAGIC, .op = GPU_IPC_GET_FENCE_PIPE};
                    GpuIpcResp presp = {0};
                    int rfd = -1;
                    if (!proxy_rpc(pctx, &preq, NULL, -1, &presp, NULL, 0, &rfd) && rfd >= 0) {
                        fcntl(rfd, F_SETFD, FD_CLOEXEC);
                        fcntl(rfd, F_SETFL, O_NONBLOCK);
                        pctx->fence_notify_rfd = rfd;
                    } else if (rfd >= 0) {
                        close(rfd);
                    }
                }
            } else if (fshm_fd >= 0) {
                close(fshm_fd);
            }
            return pctx;
        }
        if (fshm_fd >= 0) close(fshm_fd);
        close(pctx->sock);
    }
    // An unavailable supervisor must not switch an attached worker to a
    // different Metal execution model. Only standalone runs own a device.
    if (pctx->sock == DARWIN_GPU_STANDALONE) {
        pctx->direct_ctx = darwin_host_metal_backend.context_create();
        if (pctx->direct_ctx) return pctx;
    }
    pthread_mutex_destroy(&pctx->lock);
    free(pctx);
    return NULL;
}

static void proxy_context_destroy(void *vctx) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx) return;
    if (pctx->fence_notify_rfd >= 0) {
        close(pctx->fence_notify_rfd);
        pctx->fence_notify_rfd = -1;
    }
    if (pctx->fence_shm && pctx->fence_shm_size) {
        munmap(pctx->fence_shm, pctx->fence_shm_size);
        pctx->fence_shm = NULL;
        pctx->fence_shm_size = 0;
    }
    if (pctx->sock >= 0) {
        close(pctx->sock);
        pctx->sock = -1;
    }
    if (pctx->direct_ctx) {
        darwin_host_metal_backend.context_destroy(pctx->direct_ctx);
        pctx->direct_ctx = NULL;
    }
    free(pctx->submit_scratch);
    pctx->submit_scratch = NULL;
    pctx->submit_scratch_cap = 0;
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
    *caps = pctx->caps;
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
        pthread_mutex_lock(&pctx->lock);
        for (size_t i = 0; i < PROXY_MAX_SHADOW_BUFS; ++i) {
            if (!pctx->shadow_bufs[i].srv_handle) {
                pctx->shadow_bufs[i] = (ProxyShadowBuf){.srv_handle = sh, .host_va = shared_host_va, .length = (size_t)length};
                __atomic_add_fetch(&pctx->shadow_buf_count, 1, __ATOMIC_RELEASE);
                break;
            }
        }
        pthread_mutex_unlock(&pctx->lock);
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
        static uint32_t proxy_shm_seq = 0;
        int fd = -1;
        unsigned pid = (unsigned)getpid() & 0xfffffu;
        for (int attempt = 0; attempt < 4 && fd < 0; ++attempt) {
            uint32_t seq = __atomic_add_fetch(&proxy_shm_seq, 1, __ATOMIC_RELAXED);
            char name[32];
            snprintf(name, sizeof(name), "/vp-%x-%x", pid, seq);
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
    if (xdesc.backing_buffer) {
        xdesc.backing_buffer = srv_handle(gctx, xdesc.backing_buffer, VMIA_GPU_OBJ_BUFFER);
        if (xdesc.backing_buffer) {
            pthread_mutex_lock(&pctx->lock);
            for (size_t i = 0; i < PROXY_MAX_SHADOW_BUFS; ++i) {
                if (pctx->shadow_bufs[i].srv_handle == xdesc.backing_buffer) {
                    pctx->shadow_bufs[i].gpu_writable = 1;
                    break;
                }
            }
            pthread_mutex_unlock(&pctx->lock);
        }
    }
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
    if (xdesc.backing_buffer) {
        xdesc.backing_buffer = srv_handle(gctx, xdesc.backing_buffer, VMIA_GPU_OBJ_BUFFER);
        if (xdesc.backing_buffer) {
            pthread_mutex_lock(&pctx->lock);
            for (size_t i = 0; i < PROXY_MAX_SHADOW_BUFS; ++i) {
                if (pctx->shadow_bufs[i].srv_handle == xdesc.backing_buffer) {
                    pctx->shadow_bufs[i].gpu_writable = 1;
                    break;
                }
            }
            pthread_mutex_unlock(&pctx->lock);
        }
    }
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

static void *proxy_library_create_opts(void *vctx, const void *data, size_t size, int is_source,
                                       uint32_t language_version, uint32_t compile_flags) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !data || !size) return NULL;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.library_create_opts(pctx->direct_ctx, data, size, is_source, language_version, compile_flags);
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_CREATE_LIBRARY,
        .payload_len = (uint32_t)size,
        .arg0 = is_source ? 1u : 0u,
        .arg1 = language_version,
        .arg2 = compile_flags,
    };
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, data, -1, &resp, NULL, 0, NULL) != 0 || !resp.res0) return NULL;
    return (void *)(uintptr_t)resp.res0;
}

static void *proxy_library_create(void *vctx, const void *data, size_t size, int is_source) {
    return proxy_library_create_opts(vctx, data, size, is_source, 0, 0);
}

static void *proxy_stitched_library_create(void *vctx, const KernelGpuContext *gctx, const void *data, size_t size) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !data || size < sizeof(VmiaGpuStitchedHeader)) return NULL;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.stitched_library_create(pctx->direct_ctx, gctx, data, size);
    VmiaGpuStitchedHeader hdr;
    memcpy(&hdr, data, sizeof(hdr));
    if (hdr.magic != VMIA_GPU_STITCH_MAGIC) return NULL;
    size_t fn_bytes = (size_t)hdr.function_count * sizeof(uint32_t);
    if (hdr.function_count > 65536u || sizeof(hdr) + fn_bytes > size) return NULL;
    uint8_t *copy = malloc(size);
    if (!copy) return NULL;
    memcpy(copy, data, size);
    uint32_t *handles = (uint32_t *)(copy + sizeof(hdr));
    for (uint32_t i = 0; i < hdr.function_count; ++i) {
        handles[i] = srv_handle(gctx, handles[i], VMIA_GPU_OBJ_FUNCTION);
    }
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_CREATE_STITCHED_LIBRARY,
        .payload_len = (uint32_t)size,
    };
    GpuIpcResp resp = {0};
    int rc = proxy_rpc(pctx, &req, copy, -1, &resp, NULL, 0, NULL);
    free(copy);
    if (rc != 0 || !resp.res0) return NULL;
    return (void *)(uintptr_t)resp.res0;
}

static int proxy_library_get_functions(void *vctx, void *lib_obj, char *out_buf, size_t out_cap, size_t *out_len) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !lib_obj || !out_buf || !out_cap || !out_len) return -1;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.library_get_functions(pctx->direct_ctx, lib_obj, out_buf, out_cap, out_len);
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_GET_LIBRARY_FUNCTIONS,
        .arg0 = (uint64_t)(uintptr_t)lib_obj,
        .arg1 = out_cap,
    };
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, NULL, -1, &resp, out_buf, out_cap, NULL) != 0) return -1;
    *out_len = resp.payload_len;
    return 0;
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

static void *proxy_tile_pipeline_create(void *vctx, const KernelGpuContext *gctx,
                                        const VmiaGpuTilePipelineDesc *desc,
                                        VmiaGpuPipelineInfo *out_info) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !desc) return NULL;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.tile_pipeline_create(pctx->direct_ctx, gctx, desc, out_info);
    VmiaGpuTilePipelineDesc translated = *desc;
    translated.tile_library = srv_handle(gctx, desc->tile_library, VMIA_GPU_OBJ_LIBRARY);
    translated.tile_function_handle = srv_handle(gctx, desc->tile_function_handle, VMIA_GPU_OBJ_FUNCTION);
    uint32_t lfc = desc->linked_function_count < 16 ? desc->linked_function_count : 16;
    translated.linked_function_count = lfc;
    for (uint32_t i = 0; i < lfc; ++i)
        translated.linked_functions[i] = srv_handle(gctx, desc->linked_functions[i], VMIA_GPU_OBJ_FUNCTION);
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_CREATE_TILE_PIPELINE,
        .payload_len = sizeof(translated),
    };
    GpuIpcResp resp = {0};
    VmiaGpuPipelineInfo pi = {0};
    if (proxy_rpc(pctx, &req, &translated, -1, &resp, &pi, sizeof(pi), NULL) != 0 || !resp.res0) return NULL;
    if (out_info) *out_info = pi;
    return (void *)(uintptr_t)resp.res0;
}

static void proxy_pipeline_get_info(void *vctx, uint32_t kind, void *pso_obj, VmiaGpuPipelineInfo *out_info) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !pso_obj || !out_info) return;
    if (pctx->sock < 0) {
        darwin_host_metal_backend.pipeline_get_info(pctx->direct_ctx, kind, pso_obj, out_info);
        return;
    }
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_GET_PIPELINE_INFO,
        .arg0 = (uint64_t)(uintptr_t)pso_obj,
        .arg1 = kind,
    };
    GpuIpcResp resp = {0};
    proxy_rpc(pctx, &req, NULL, -1, &resp, out_info, sizeof(*out_info), NULL);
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

static void *proxy_event_create(void *vctx, int is_shared) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx) return NULL;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.event_create(pctx->direct_ctx, is_shared);
    GpuIpcReq req = {.magic = GPU_IPC_MAGIC, .op = GPU_IPC_CREATE_EVENT, .arg0 = is_shared ? 1u : 0u};
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, NULL, -1, &resp, NULL, 0, NULL) != 0 || !resp.res0) return NULL;
    return (void *)(uintptr_t)resp.res0;
}

static int proxy_event_op(void *vctx, void *event_obj, uint32_t op_kind, uint64_t value, uint64_t timeout_ms, uint64_t *out_val) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !event_obj) return -1;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.event_op(pctx->direct_ctx, event_obj, op_kind, value, timeout_ms, out_val);
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_EVENT_OP,
        .flags = op_kind,
        .arg0 = (uint64_t)(uintptr_t)event_obj,
        .arg1 = value,
        .arg2 = timeout_ms,
    };
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, NULL, -1, &resp, NULL, 0, NULL) != 0) return -1;
    if (out_val) *out_val = resp.res0;
    return 0;
}

static void *proxy_vft_create(void *vctx, const KernelGpuContext *gctx, uint32_t pso_handle, uint32_t pso_kind, uint32_t func_count) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx) return NULL;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.vft_create(pctx->direct_ctx, gctx, pso_handle, pso_kind, func_count);
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_CREATE_VFT,
        .arg0 = srv_handle(gctx, pso_handle, pso_kind),
        .arg1 = pso_kind,
        .arg2 = func_count,
    };
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, NULL, -1, &resp, NULL, 0, NULL) != 0 || !resp.res0) return NULL;
    return (void *)(uintptr_t)resp.res0;
}

static void *proxy_func_handle_get(void *vctx, const KernelGpuContext *gctx, uint32_t pso_handle, uint32_t pso_kind, uint32_t fn_handle) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx) return NULL;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.func_handle_get(pctx->direct_ctx, gctx, pso_handle, pso_kind, fn_handle);
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_GET_FUNC_HANDLE,
        .arg0 = srv_handle(gctx, pso_handle, pso_kind),
        .arg1 = pso_kind,
        .arg2 = srv_handle(gctx, fn_handle, VMIA_GPU_OBJ_FUNCTION),
    };
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, NULL, -1, &resp, NULL, 0, NULL) != 0 || !resp.res0) return NULL;
    return (void *)(uintptr_t)resp.res0;
}

static int proxy_vft_set_func(void *vctx, const KernelGpuContext *gctx, uint32_t vft_handle, uint32_t fh_handle, uint32_t index) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx) return -1;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.vft_set_func(pctx->direct_ctx, gctx, vft_handle, fh_handle, index);
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_SET_VFT_FUNC,
        .arg0 = srv_handle(gctx, vft_handle, VMIA_GPU_OBJ_VISIBLE_FUNC_TABLE),
        .arg1 = srv_handle(gctx, fh_handle, VMIA_GPU_OBJ_FUNC_HANDLE),
        .arg2 = index,
    };
    GpuIpcResp resp = {0};
    return proxy_rpc(pctx, &req, NULL, -1, &resp, NULL, 0, NULL);
}

static void *proxy_icb_create(void *vctx, const VmiaGpuIcbDesc *desc) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !desc) return NULL;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.icb_create(pctx->direct_ctx, desc);
    GpuIpcReq req = {.magic = GPU_IPC_MAGIC, .op = GPU_IPC_CREATE_ICB, .payload_len = sizeof(*desc)};
    GpuIpcResp resp = {0};
    if (proxy_rpc(pctx, &req, desc, -1, &resp, NULL, 0, NULL) != 0 || !resp.res0) return NULL;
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
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_DESTROY_OBJECT,
        .flags = GPU_IPC_FLAG_NOREPLY,
        .arg0 = sh,
    };
    pthread_mutex_lock(&pctx->lock);
    if (kind == VMIA_GPU_OBJ_BUFFER) {
        for (size_t i = 0; i < PROXY_MAX_SHADOW_BUFS; ++i) {
            if (pctx->shadow_bufs[i].srv_handle == sh) {
                pctx->shadow_bufs[i] = (ProxyShadowBuf){0};
                __atomic_sub_fetch(&pctx->shadow_buf_count, 1, __ATOMIC_RELEASE);
                break;
            }
        }
    }
    (void)send_all_fd2(pctx->sock, &req, sizeof(req), NULL, 0, -1);
    pthread_mutex_unlock(&pctx->lock);
}

static void mark_shadow_buf_writable(GpuProxyCtx *pctx, uint32_t sh) {
    if (!pctx || !sh) return;
    pthread_mutex_lock(&pctx->lock);
    for (size_t i = 0; i < PROXY_MAX_SHADOW_BUFS; ++i) {
        if (pctx->shadow_bufs[i].srv_handle == sh) {
            pctx->shadow_bufs[i].gpu_writable = 1;
            break;
        }
    }
    pthread_mutex_unlock(&pctx->lock);
}

static void translate_cmd_stream(GpuProxyCtx *pctx, const KernelGpuContext *gctx, uint8_t *buf, size_t len) {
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
        case VMIA_GPU_CMD_SET_TILE_BUFFER:
            if (hdr.size >= sizeof(VmiaGpuCmdBindBuffer)) {
                VmiaGpuCmdBindBuffer bb;
                memcpy(&bb, cmd, sizeof(bb));
                bb.handle = srv_handle(gctx, bb.handle, VMIA_GPU_OBJ_BUFFER);
                if (hdr.op == VMIA_GPU_CMD_SET_COMPUTE_BUFFER) mark_shadow_buf_writable(pctx, bb.handle);
                memcpy(cmd, &bb, sizeof(bb));
            }
            break;
        case VMIA_GPU_CMD_SET_VERTEX_TEXTURE:
        case VMIA_GPU_CMD_SET_FRAGMENT_TEXTURE:
        case VMIA_GPU_CMD_SET_COMPUTE_TEXTURE:
        case VMIA_GPU_CMD_SET_TILE_TEXTURE:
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
        case VMIA_GPU_CMD_SET_TILE_SAMPLER:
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
                mark_shadow_buf_writable(pctx, bc.dst_buffer);
                memcpy(cmd, &bc, sizeof(bc));
            }
            break;
        case VMIA_GPU_CMD_BLIT_FILL_BUF:
            if (hdr.size >= sizeof(VmiaGpuCmdBlitFillBuf)) {
                VmiaGpuCmdBlitFillBuf bf;
                memcpy(&bf, cmd, sizeof(bf));
                bf.buffer = srv_handle(gctx, bf.buffer, VMIA_GPU_OBJ_BUFFER);
                mark_shadow_buf_writable(pctx, bf.buffer);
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
        case VMIA_GPU_CMD_SIGNAL_EVENT:
        case VMIA_GPU_CMD_WAIT_EVENT:
            if (hdr.size >= sizeof(VmiaGpuCmdEventOp)) {
                VmiaGpuCmdEventOp eo;
                memcpy(&eo, cmd, sizeof(eo));
                eo.event = srv_handle(gctx, eo.event, VMIA_GPU_OBJ_EVENT);
                memcpy(cmd, &eo, sizeof(eo));
            }
            break;
        case VMIA_GPU_CMD_USE_RESOURCE:
            if (hdr.size >= sizeof(VmiaGpuCmdUseResource)) {
                VmiaGpuCmdUseResource ur;
                memcpy(&ur, cmd, sizeof(ur));
                ur.resource = srv_handle(gctx, ur.resource, ur.resource_kind);
                memcpy(cmd, &ur, sizeof(ur));
            }
            break;
        case VMIA_GPU_CMD_SET_TESSELLATION_FACTOR_BUF:
            if (hdr.size >= sizeof(VmiaGpuCmdTessFactorBuf)) {
                VmiaGpuCmdTessFactorBuf tf;
                memcpy(&tf, cmd, sizeof(tf));
                tf.buffer = srv_handle(gctx, tf.buffer, VMIA_GPU_OBJ_BUFFER);
                memcpy(cmd, &tf, sizeof(tf));
            }
            break;
        case VMIA_GPU_CMD_DRAW_PATCHES:
        case VMIA_GPU_CMD_DRAW_INDEXED_PATCHES:
            if (hdr.size >= sizeof(VmiaGpuCmdDrawPatches)) {
                VmiaGpuCmdDrawPatches dp;
                memcpy(&dp, cmd, sizeof(dp));
                dp.patch_index_buffer = srv_handle(gctx, dp.patch_index_buffer, VMIA_GPU_OBJ_BUFFER);
                dp.control_point_index_buffer = srv_handle(gctx, dp.control_point_index_buffer, VMIA_GPU_OBJ_BUFFER);
                memcpy(cmd, &dp, sizeof(dp));
            }
            break;
        case VMIA_GPU_CMD_SET_VISIBLE_FUNC_TABLE:
            if (hdr.size >= sizeof(VmiaGpuCmdBindVft)) {
                VmiaGpuCmdBindVft bv;
                memcpy(&bv, cmd, sizeof(bv));
                bv.table = srv_handle(gctx, bv.table, VMIA_GPU_OBJ_VISIBLE_FUNC_TABLE);
                memcpy(cmd, &bv, sizeof(bv));
            }
            break;
        case VMIA_GPU_CMD_EXEC_ICB:
            if (hdr.size >= sizeof(VmiaGpuCmdExecIcb)) {
                VmiaGpuCmdExecIcb ei;
                memcpy(&ei, cmd, sizeof(ei));
                ei.icb = srv_handle(gctx, ei.icb, VMIA_GPU_OBJ_ICB);
                ei.indirect_buffer = srv_handle(gctx, ei.indirect_buffer, VMIA_GPU_OBJ_BUFFER);
                memcpy(cmd, &ei, sizeof(ei));
            }
            break;
        case VMIA_GPU_CMD_RESET_ICB:
        case VMIA_GPU_CMD_OPT_ICB:
        case VMIA_GPU_CMD_COPY_ICB:
            if (hdr.size >= sizeof(VmiaGpuCmdCopyIcb)) {
                VmiaGpuCmdCopyIcb ci;
                memcpy(&ci, cmd, sizeof(ci));
                ci.src_icb = srv_handle(gctx, ci.src_icb, VMIA_GPU_OBJ_ICB);
                ci.dst_icb = srv_handle(gctx, ci.dst_icb, VMIA_GPU_OBJ_ICB);
                memcpy(cmd, &ci, sizeof(ci));
            }
            break;
        default:
            break;
        }
        off += hdr.size;
    }
}

static void sync_shadow_bufs(GpuProxyCtx *pctx) {
    if (!__atomic_load_n(&pctx->shadow_buf_count, __ATOMIC_ACQUIRE)) return;
    for (size_t i = 0; i < PROXY_MAX_SHADOW_BUFS; ++i) {
        pthread_mutex_lock(&pctx->lock);
        ProxyShadowBuf sb = pctx->shadow_bufs[i];
        pthread_mutex_unlock(&pctx->lock);
        if (!sb.srv_handle || !sb.host_va || !sb.length) continue;
        // Safely snapshot guest shadow buffer via mach_vm_read_overwrite before sending
        // GpuIpcReq so an unmapped guest VA can never cause sendmsg EFAULT mid-frame.
        uint8_t *tmp = malloc(sb.length);
        if (!tmp) continue;
        mach_vm_size_t got = 0;
        kern_return_t kr = mach_vm_read_overwrite(mach_task_self(),
                                                  (mach_vm_address_t)(uintptr_t)sb.host_va,
                                                  (mach_vm_size_t)sb.length,
                                                  (mach_vm_address_t)(uintptr_t)tmp,
                                                  &got);
        if (kr != KERN_SUCCESS || got != sb.length) {
            free(tmp);
            pthread_mutex_lock(&pctx->lock);
            if (pctx->shadow_bufs[i].srv_handle == sb.srv_handle) {
                pctx->shadow_bufs[i] = (ProxyShadowBuf){0};
                __atomic_sub_fetch(&pctx->shadow_buf_count, 1, __ATOMIC_RELEASE);
            }
            pthread_mutex_unlock(&pctx->lock);
            continue;
        }
        GpuIpcReq wreq = {
            .magic = GPU_IPC_MAGIC,
            .op = GPU_IPC_WRITE_BUFFER,
            .payload_len = (uint32_t)sb.length,
            .flags = GPU_IPC_FLAG_NOREPLY,
            .arg0 = sb.srv_handle,
        };
        pthread_mutex_lock(&pctx->lock);
        (void)send_all_fd2(pctx->sock, &wreq, sizeof(wreq), tmp, sb.length, -1);
        pthread_mutex_unlock(&pctx->lock);
        free(tmp);
    }
}

static int proxy_submit(void *vctx, const KernelGpuContext *gctx,
                        const void *cmd_bytes, size_t cmd_len, uint64_t *fence_out) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx) return -1;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.submit(pctx->direct_ctx, gctx, cmd_bytes, cmd_len, fence_out);
    sync_shadow_bufs(pctx);
    int async_submit = (pctx->fence_shm != NULL && pctx->fence_notify_rfd >= 0);
    if (async_submit) {
        pthread_mutex_lock(&pctx->lock);
        uint8_t *copy = NULL;
        int copy_owned = 0;
        size_t send_len = 0;
        if (cmd_bytes && cmd_len > 0) {
            if (cmd_len <= 1024u * 1024u) {
                if (cmd_len > pctx->submit_scratch_cap) {
                    size_t cap = cmd_len < 16384u ? 16384u : cmd_len;
                    uint8_t *nb = realloc(pctx->submit_scratch, cap);
                    if (!nb) {
                        pthread_mutex_unlock(&pctx->lock);
                        return -1;
                    }
                    pctx->submit_scratch = nb;
                    pctx->submit_scratch_cap = cap;
                }
                copy = pctx->submit_scratch;
            } else {
                copy = malloc(cmd_len);
                if (!copy) {
                    pthread_mutex_unlock(&pctx->lock);
                    return -1;
                }
                copy_owned = 1;
            }
            memcpy(copy, cmd_bytes, cmd_len);
            translate_cmd_stream(pctx, gctx, copy, cmd_len);
            send_len = cmd_len;
        }
        uint64_t fence = pctx->next_fence++;
        GpuIpcReq req = {
            .magic = GPU_IPC_MAGIC,
            .op = GPU_IPC_SUBMIT,
            .payload_len = (uint32_t)send_len,
            .flags = GPU_IPC_FLAG_NOREPLY,
            .arg0 = fence,
        };
        int err = send_all_fd2(pctx->sock, &req, sizeof(req), copy, send_len, -1);
        pthread_mutex_unlock(&pctx->lock);
        if (copy_owned) free(copy);
        if (!err && fence_out) *fence_out = fence;
        return err ? -1 : 0;
    }
    uint8_t *copy = NULL;
    int copy_owned = 0;
    size_t send_len = 0;
    if (cmd_bytes && cmd_len > 0) {
        if (cmd_len <= 1024u * 1024u) {
            if (cmd_len > pctx->submit_scratch_cap) {
                size_t cap = cmd_len < 16384u ? 16384u : cmd_len;
                uint8_t *nb = realloc(pctx->submit_scratch, cap);
                if (!nb) return -1;
                pctx->submit_scratch = nb;
                pctx->submit_scratch_cap = cap;
            }
            copy = pctx->submit_scratch;
        } else {
            copy = malloc(cmd_len);
            if (!copy) return -1;
            copy_owned = 1;
        }
        memcpy(copy, cmd_bytes, cmd_len);
        translate_cmd_stream(pctx, gctx, copy, cmd_len);
        send_len = cmd_len;
    }
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_SUBMIT,
        .payload_len = (uint32_t)send_len,
    };
    GpuIpcResp resp = {0};
    int err = proxy_rpc(pctx, &req, copy, -1, &resp, NULL, 0, NULL);
    if (copy_owned) free(copy);
    if (!err) {
        if (fence_out) *fence_out = resp.res0;
        if (resp.res1) {
            uint64_t prev = __atomic_load_n(&pctx->completed_fence, __ATOMIC_RELAXED);
            while (resp.res0 > prev &&
                   !__atomic_compare_exchange_n(&pctx->completed_fence, &prev, resp.res0, 1,
                                                __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
        }
    }
    return err;
}

static void readback_shadow_bufs(GpuProxyCtx *pctx) {
    for (size_t i = 0; i < PROXY_MAX_SHADOW_BUFS; ++i) {
        pthread_mutex_lock(&pctx->lock);
        ProxyShadowBuf sb = pctx->shadow_bufs[i];
        pthread_mutex_unlock(&pctx->lock);
        if (!sb.srv_handle || !sb.host_va || !sb.length || !sb.gpu_writable || sb.length > UINT64_C(64) * 1024 * 1024)
            continue;
        uint8_t *tmp = malloc(sb.length);
        if (!tmp) continue;
        GpuIpcReq rreq = {
            .magic = GPU_IPC_MAGIC,
            .op = GPU_IPC_READ_BUFFER,
            .arg0 = sb.srv_handle,
            .arg1 = sb.length,
        };
        GpuIpcResp rresp = {0};
        if (proxy_rpc(pctx, &rreq, NULL, -1, &rresp, tmp, sb.length, NULL) == 0 && rresp.payload_len > 0) {
            size_t got_len = rresp.payload_len < sb.length ? rresp.payload_len : sb.length;
            kern_return_t kr = vm_write(mach_task_self(),
                                        (vm_address_t)(uintptr_t)sb.host_va,
                                        (vm_offset_t)(uintptr_t)tmp,
                                        (mach_msg_type_number_t)got_len);
            if (kr != KERN_SUCCESS) {
                pthread_mutex_lock(&pctx->lock);
                if (pctx->shadow_bufs[i].srv_handle == sb.srv_handle)
                    pctx->shadow_bufs[i] = (ProxyShadowBuf){0};
                pthread_mutex_unlock(&pctx->lock);
            }
        }
        free(tmp);
    }
}

static int proxy_wait_fence(void *vctx, uint64_t fence) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx) return -1;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.wait_fence(pctx->direct_ctx, fence);
    if (fence && fence <= __atomic_load_n(&pctx->completed_fence, __ATOMIC_ACQUIRE))
        return 0;
    if (fence && pctx->fence_shm) {
        uint64_t done = __atomic_load_n(&pctx->fence_shm->completed_fence, __ATOMIC_ACQUIRE);
        if (done >= fence) return 0;
        if (pctx->fence_notify_rfd >= 0) {
            __atomic_add_fetch(&pctx->fence_shm->waiters, 1, __ATOMIC_SEQ_CST);
            int broken = 0;
            for (;;) {
                done = __atomic_load_n(&pctx->fence_shm->completed_fence, __ATOMIC_ACQUIRE);
                if (done >= fence) break;
                struct pollfd pfd = {.fd = pctx->fence_notify_rfd, .events = POLLIN};
                int pr = poll(&pfd, 1, 20);
                if (pr > 0) {
                    if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
                        broken = 1;
                        break;
                    }
                    uint8_t drain[64];
                    while (read(pctx->fence_notify_rfd, drain, sizeof(drain)) > 0) {}
                } else if (pr < 0 && errno != EINTR) {
                    broken = 1;
                    break;
                }
            }
            __atomic_sub_fetch(&pctx->fence_shm->waiters, 1, __ATOMIC_RELEASE);
            if (!broken) return 0;
        }
    }
    GpuIpcReq req = {.magic = GPU_IPC_MAGIC, .op = GPU_IPC_WAIT_FENCE, .arg0 = fence};
    GpuIpcResp resp = {0};
    int err = proxy_rpc(pctx, &req, NULL, -1, &resp, NULL, 0, NULL);
    if (!err) readback_shadow_bufs(pctx);
    if (!err && fence) {
        uint64_t prev = __atomic_load_n(&pctx->completed_fence, __ATOMIC_RELAXED);
        while (fence > prev &&
               !__atomic_compare_exchange_n(&pctx->completed_fence, &prev, fence, 1,
                                            __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    }
    return err;
}

static int proxy_texture_upload(void *vctx, void *tex_obj, const VmiaGpuTexUploadDesc *desc, const void *pixels) {
    GpuProxyCtx *pctx = (GpuProxyCtx *)vctx;
    if (!pctx || !tex_obj || !desc || !pixels) return -1;
    if (pctx->sock < 0)
        return darwin_host_metal_backend.texture_upload(pctx->direct_ctx, tex_obj, desc, pixels);
    size_t total = sizeof(*desc) + (size_t)desc->pixels_size;
    if (total > GPU_IPC_MAX_PAYLOAD) return -1;
    VmiaGpuTexUploadDesc td = *desc;
    td.texture = (uint32_t)(uintptr_t)tex_obj;
    GpuIpcReq req = {
        .magic = GPU_IPC_MAGIC,
        .op = GPU_IPC_UPLOAD_TEXTURE,
        .payload_len = (uint32_t)total,
        .flags = GPU_IPC_FLAG_NOREPLY,
    };
    const void *bufs[3] = {&req, &td, pixels};
    size_t lens[3] = {sizeof(req), sizeof(td), (size_t)desc->pixels_size};
    pthread_mutex_lock(&pctx->lock);
    int err = send_all_iov(pctx->sock, bufs, lens, 3, -1);
    pthread_mutex_unlock(&pctx->lock);
    return err ? -1 : 0;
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
    .library_create_opts = proxy_library_create_opts,
    .stitched_library_create = proxy_stitched_library_create,
    .library_get_functions = proxy_library_get_functions,
    .get_function_type = proxy_get_function_type,
    .function_create = proxy_function_create,
    .render_pipeline_create = proxy_render_pipeline_create,
    .tile_pipeline_create = proxy_tile_pipeline_create,
    .compute_pipeline_create = proxy_compute_pipeline_create,
    .pipeline_get_info = proxy_pipeline_get_info,
    .sampler_create = proxy_sampler_create,
    .depth_stencil_create = proxy_depth_stencil_create,
    .fence_create = proxy_fence_create,
    .event_create = proxy_event_create,
    .event_op = proxy_event_op,
    .vft_create = proxy_vft_create,
    .func_handle_get = proxy_func_handle_get,
    .vft_set_func = proxy_vft_set_func,
    .icb_create = proxy_icb_create,
    .object_destroy = proxy_object_destroy,
    .submit = proxy_submit,
    .wait_fence = proxy_wait_fence,
    .texture_upload = proxy_texture_upload,
    .texture_read = proxy_texture_read,
};
