#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { VMIA_PENDING_SURFACE_CMDS_MAX = 8 };
static pthread_mutex_t g_surface_cmd_lock = PTHREAD_MUTEX_INITIALIZER;
static id<MTLCommandBuffer> g_pending_surface_cmds[VMIA_PENDING_SURFACE_CMDS_MAX];
static unsigned g_pending_surface_count = 0;

void vmia_gpu_metal_flush_surfaces(void) {
    @autoreleasepool {
        id<MTLCommandBuffer> local[VMIA_PENDING_SURFACE_CMDS_MAX];
        unsigned count = 0;
        pthread_mutex_lock(&g_surface_cmd_lock);
        count = g_pending_surface_count;
        for (unsigned i = 0; i < count; ++i) {
            local[i] = g_pending_surface_cmds[i];
            g_pending_surface_cmds[i] = nil;
        }
        g_pending_surface_count = 0;
        pthread_mutex_unlock(&g_surface_cmd_lock);
        for (unsigned i = 0; i < count; ++i) {
            if (local[i] && local[i].status < MTLCommandBufferStatusCompleted)
                [local[i] waitUntilCompleted];
        }
    }
}
#include <sys/mman.h>
#include <unistd.h>

#include "host/darwin/gpu_ipc.h"
#include "host/darwin/gpu_metal.h"

static void gpu_diag_log(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    size_t len = (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1;
    (void)write(STDERR_FILENO, buf, len);
    int fd = open("/tmp/vmia-gpu-diag.log", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd >= 0) {
        (void)write(fd, buf, len);
        close(fd);
    }
}

typedef struct {
    GpuFenceShm *shm;
    size_t shm_size;
    int notify_wfd;
    uint32_t refcount;
} HostMetalFenceState;

static void metal_fence_state_retain(HostMetalFenceState *fs) {
    if (fs) __atomic_add_fetch(&fs->refcount, 1, __ATOMIC_RELAXED);
}

static void metal_fence_state_release(HostMetalFenceState *fs) {
    if (!fs) return;
    if (__atomic_sub_fetch(&fs->refcount, 1, __ATOMIC_ACQ_REL) == 0) {
        if (fs->notify_wfd >= 0) close(fs->notify_wfd);
        if (fs->shm && fs->shm_size) munmap(fs->shm, fs->shm_size);
        free(fs);
    }
}

static void metal_fence_signal(HostMetalFenceState *fs, uint64_t fence) {
    if (!fs || !fs->shm || !fence) return;
    uint64_t prev = __atomic_load_n(&fs->shm->completed_fence, __ATOMIC_RELAXED);
    while (fence > prev &&
           !__atomic_compare_exchange_n(&fs->shm->completed_fence, &prev, fence, 1,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
    if (fs->notify_wfd >= 0 && __atomic_load_n(&fs->shm->waiters, __ATOMIC_ACQUIRE) > 0) {
        uint8_t b = 1;
        (void)write(fs->notify_wfd, &b, 1);
    }
}

typedef struct {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    pthread_mutex_t cmd_lock;
    id<MTLCommandBuffer> last_cmd;
    uint64_t last_fence;
    HostMetalFenceState *fence_state;
    uint32_t fallback_surface_count;
} HostMetalContext;

static void metal_wait_last_cmd(HostMetalContext *ctx) {
    if (!ctx) return;
    pthread_mutex_lock(&ctx->cmd_lock);
    id<MTLCommandBuffer> cb = ctx->last_cmd;
    ctx->last_cmd = nil;
    pthread_mutex_unlock(&ctx->cmd_lock);
    if (cb) [cb waitUntilCompleted];
}

typedef struct {
    id<MTLBuffer> buffer;
    void *guest_host_va;
    uint64_t length;
    int zero_copy;
} HostMetalBuffer;

typedef struct {
    id<MTLTexture> texture;
    id<MTLBuffer> backing_buffer; // zero-copy MTLBuffer over guest IOSurface/backing pages when page-aligned
    int zero_copy_surface;        // 1 when texture itself is a linear view directly over guest IOSurface pages
    IOSurfaceRef iosurface;
    uint32_t plane_count;
    VmiaGpuSurfacePlane planes[4];
    void *guest_pixels_va;
    uint64_t pixels_size;
    uint32_t width;
    uint32_t height;
    uint32_t bytes_per_row;
} HostMetalTexture;

static int is_planar_pixel_format(uint32_t pixel_format) {
    return (pixel_format >= 500u && pixel_format < 550u) || pixel_format == 560u;
}

static IOSurfaceRef create_host_iosurface_for_desc(const VmiaGpuTextureDesc *desc) {
    if (!desc || !desc->width || !desc->height || !desc->pixels_size) return NULL;
    NSMutableArray *planeInfos = nil;
    uint32_t pcount = desc->plane_count <= 4 ? desc->plane_count : 4u;
    if (pcount >= 2) {
        planeInfos = [NSMutableArray arrayWithCapacity:pcount];
        for (uint32_t p = 0; p < pcount; ++p) {
            const VmiaGpuSurfacePlane *pl = &desc->planes[p];
            if (!pl->width || !pl->height || !pl->bytes_per_row || pl->offset >= desc->pixels_size) return NULL;
            uint64_t psz = pl->size ? pl->size : (uint64_t)pl->bytes_per_row * pl->height;
            if (pl->offset + psz > desc->pixels_size) psz = desc->pixels_size - pl->offset;
            [planeInfos addObject:@{
                (id)kIOSurfacePlaneWidth: @(pl->width),
                (id)kIOSurfacePlaneHeight: @(pl->height),
                (id)kIOSurfacePlaneBytesPerElement: @(pl->bytes_per_element ? pl->bytes_per_element : 1u),
                (id)kIOSurfacePlaneBytesPerRow: @(pl->bytes_per_row),
                (id)kIOSurfacePlaneOffset: @(pl->offset),
                (id)kIOSurfacePlaneSize: @(psz),
            }];
        }
    }
    uint32_t candidates[4] = {
        desc->surface_pixel_format,
        0x34343466u, /* '444f' */
        0x34323076u, /* '420v' */
        0u,
    };
    for (int i = 0; i < 4; ++i) {
        uint32_t fcc = candidates[i];
        if (!fcc) continue;
        if (i > 0 && fcc == candidates[0]) continue;
        NSMutableDictionary *props = [@{
            (id)kIOSurfaceWidth: @(desc->width),
            (id)kIOSurfaceHeight: @(desc->height),
            (id)kIOSurfaceAllocSize: @(desc->pixels_size),
            (id)kIOSurfacePixelFormat: @(fcc),
        } mutableCopy];
        if (planeInfos) {
            props[(id)kIOSurfacePlaneInfo] = planeInfos;
        } else if (desc->bytes_per_row) {
            uint32_t bpe = desc->bytes_per_row / desc->width;
            if (!bpe) bpe = 4;
            props[(id)kIOSurfaceBytesPerElement] = @(bpe);
            props[(id)kIOSurfaceBytesPerRow] = @(desc->bytes_per_row);
        }
        IOSurfaceRef surf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (surf) return surf;
    }
    return NULL;
}

static void sync_iosurface_from_guest(const HostMetalTexture *ht) {
    if (!ht || !ht->iosurface || !ht->guest_pixels_va || !ht->pixels_size) return;
    if (IOSurfaceLock(ht->iosurface, 0, NULL) != kIOReturnSuccess) return;
    const uint8_t *srcBase = (const uint8_t *)ht->guest_pixels_va;
    size_t surfAlloc = IOSurfaceGetAllocSize(ht->iosurface);
    size_t dstPlanes = IOSurfaceGetPlaneCount(ht->iosurface);
    if (ht->plane_count >= 2 && dstPlanes >= ht->plane_count) {
        for (uint32_t p = 0; p < ht->plane_count && p < 4u; ++p) {
            const VmiaGpuSurfacePlane *pl = &ht->planes[p];
            if (pl->offset >= ht->pixels_size) continue;
            uint8_t *dst = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(ht->iosurface, p);
            size_t dstBpr = IOSurfaceGetBytesPerRowOfPlane(ht->iosurface, p);
            size_t dstH = IOSurfaceGetHeightOfPlane(ht->iosurface, p);
            size_t rows = pl->height < dstH ? pl->height : dstH;
            size_t rowCopy = pl->bytes_per_row < dstBpr ? pl->bytes_per_row : dstBpr;
            const uint8_t *src = srcBase + pl->offset;
            uint64_t avail = ht->pixels_size - pl->offset;
            if (pl->bytes_per_row == dstBpr && (uint64_t)dstBpr * rows <= avail && dstBpr * rows <= surfAlloc) {
                memcpy(dst, src, dstBpr * rows);
            } else {
                for (size_t r = 0; r < rows; ++r) {
                    uint64_t soff = (uint64_t)r * pl->bytes_per_row;
                    if (soff >= avail) break;
                    size_t n = rowCopy;
                    if (n > avail - soff) n = (size_t)(avail - soff);
                    memcpy(dst + r * dstBpr, src + soff, n);
                }
            }
        }
    } else {
        uint8_t *dst = (uint8_t *)IOSurfaceGetBaseAddress(ht->iosurface);
        size_t dstBpr = IOSurfaceGetBytesPerRow(ht->iosurface);
        size_t dstH = IOSurfaceGetHeight(ht->iosurface);
        size_t rows = ht->height < dstH ? ht->height : dstH;
        size_t rowCopy = ht->bytes_per_row < dstBpr ? ht->bytes_per_row : dstBpr;
        if (ht->bytes_per_row == dstBpr && (uint64_t)dstBpr * rows <= ht->pixels_size && dstBpr * rows <= surfAlloc) {
            memcpy(dst, srcBase, dstBpr * rows);
        } else if (dst && dstBpr && rowCopy) {
            for (size_t r = 0; r < rows; ++r) {
                uint64_t soff = (uint64_t)r * ht->bytes_per_row;
                if (soff >= ht->pixels_size) break;
                size_t n = rowCopy;
                if (n > ht->pixels_size - soff) n = (size_t)(ht->pixels_size - soff);
                memcpy(dst + r * dstBpr, srcBase + soff, n);
            }
        }
    }
    IOSurfaceUnlock(ht->iosurface, 0, NULL);
}

typedef struct {
    id<MTLLibrary> library;
} HostMetalLibrary;

typedef struct {
    id<MTLRenderPipelineState> state;
} HostMetalRenderPipeline;

typedef struct {
    id<MTLComputePipelineState> state;
} HostMetalComputePipeline;

typedef struct {
    id<MTLSamplerState> state;
} HostMetalSampler;

typedef struct {
    id<MTLDepthStencilState> state;
} HostMetalDepthStencil;

typedef struct {
    id<MTLFunction> function;
} HostMetalFunction;

typedef struct {
    id<MTLFence> fence;
} HostMetalFence;

typedef struct {
    id<MTLEvent> event;
    int is_shared;
} HostMetalEvent;

typedef struct {
    id<MTLVisibleFunctionTable> table;
} HostMetalVft;

typedef struct {
    id<MTLFunctionHandle> handle;
} HostMetalFuncHandle;

typedef struct {
    id<MTLIndirectCommandBuffer> icb;
} HostMetalIcb;

static id<MTLDevice> shared_host_device(void) {
    static id<MTLDevice> dev = nil;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    if (!dev) {
        dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            NSArray<id<MTLDevice>> *all = MTLCopyAllDevices();
            if (all.count > 0) dev = all[0];
        }
        if (!dev) fprintf(stderr, "[vmia-gpu] WARNING: MTLCreateSystemDefaultDevice() and MTLCopyAllDevices() returned nil!\n");
    }
    id<MTLDevice> res = dev;
    pthread_mutex_unlock(&mu);
    return res;
}

static void *metal_context_create(void) {
    @autoreleasepool {
        id<MTLDevice> dev = shared_host_device();
        if (!dev) return NULL;
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) return NULL;
        HostMetalContext *ctx = calloc(1, sizeof(*ctx));
        if (!ctx) return NULL;
        pthread_mutex_init(&ctx->cmd_lock, NULL);
        ctx->device = dev;
        ctx->queue = q;
        return ctx;
    }
}

void darwin_host_metal_set_fence_shm(void *vctx, void *shm_ptr, size_t shm_size, int notify_wfd) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx || !shm_ptr || shm_size < sizeof(GpuFenceShm)) {
        if (notify_wfd >= 0) close(notify_wfd);
        if (shm_ptr && shm_size) munmap(shm_ptr, shm_size);
        return;
    }
    HostMetalFenceState *fs = calloc(1, sizeof(*fs));
    if (!fs) {
        if (notify_wfd >= 0) close(notify_wfd);
        munmap(shm_ptr, shm_size);
        return;
    }
    fs->shm = (GpuFenceShm *)shm_ptr;
    fs->shm_size = shm_size;
    fs->notify_wfd = notify_wfd;
    fs->refcount = 1;
    if (ctx->fence_state) metal_fence_state_release(ctx->fence_state);
    ctx->fence_state = fs;
}

void darwin_host_metal_signal_fence(void *vctx, uint64_t fence) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (ctx && ctx->fence_state && fence) metal_fence_signal(ctx->fence_state, fence);
}

static void metal_context_destroy(void *vctx) {
    if (!vctx) return;
    @autoreleasepool {
        HostMetalContext *ctx = (HostMetalContext *)vctx;
        metal_wait_last_cmd(ctx);
        vmia_gpu_metal_flush_surfaces();
        if (ctx->fence_state) {
            metal_fence_state_release(ctx->fence_state);
            ctx->fence_state = NULL;
        }
        pthread_mutex_destroy(&ctx->cmd_lock);
        ctx->queue = nil;
        ctx->device = nil;
        free(ctx);
    }
}

static void metal_get_caps(void *vctx, VmiaGpuCaps *caps) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx || !ctx->device || !caps) return;
    @autoreleasepool {
        caps->max_buffer_length = (uint64_t)[ctx->device maxBufferLength];
        if (caps->max_buffer_length > UINT64_C(256) * 1024 * 1024)
            caps->max_buffer_length = UINT64_C(256) * 1024 * 1024;
        caps->recommended_max_working_set_size = [ctx->device recommendedMaxWorkingSetSize];
        if ([ctx->device hasUnifiedMemory]) caps->flags |= 2u;
    }
}

static void *metal_buffer_create(void *vctx, void *shared_host_va, uint64_t length, uint32_t options) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx || !ctx->device || !length) return NULL;
    (void)options;
    @autoreleasepool {
        size_t page = (size_t)getpagesize();
        id<MTLBuffer> buf = nil;
        int zero_copy = 0;
        if (shared_host_va && ((uintptr_t)shared_host_va & (page - 1)) == 0 && (length & (page - 1)) == 0) {
            buf = [ctx->device newBufferWithBytesNoCopy:shared_host_va
                                                 length:(NSUInteger)length
                                                options:MTLResourceStorageModeShared
                                            deallocator:nil];
            if (buf) zero_copy = 1;
        }
        if (!buf) {
            buf = [ctx->device newBufferWithLength:(NSUInteger)length options:MTLResourceStorageModeShared];
            if (!buf) return NULL;
            if (shared_host_va) memcpy([buf contents], shared_host_va, (size_t)length);
        }
        HostMetalBuffer *hb = calloc(1, sizeof(*hb));
        if (!hb) return NULL;
        hb->buffer = buf;
        hb->guest_host_va = shared_host_va;
        hb->length = length;
        hb->zero_copy = zero_copy;
        return hb;
    }
}

static void *metal_texture_create(void *vctx, const KernelGpuContext *gctx,
                                  const VmiaGpuTextureDesc *desc, void *shared_pixels_host_va) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx || !ctx->device || !desc) return NULL;
    @autoreleasepool {
        if (desc->parent_texture && gctx) {
            HostMetalTexture *pt = kernel_gpu_lookup(gctx, desc->parent_texture, VMIA_GPU_OBJ_TEXTURE);
            if (!pt || !pt->texture) return NULL;
            MTLPixelFormat fmt = desc->pixel_format ? (MTLPixelFormat)desc->pixel_format : pt->texture.pixelFormat;
            MTLTextureType ttype = desc->texture_type ? (MTLTextureType)desc->texture_type : pt->texture.textureType;
            NSRange lvls = NSMakeRange(desc->base_level, desc->level_count ? desc->level_count : pt->texture.mipmapLevelCount);
            NSRange slcs = NSMakeRange(desc->base_slice, desc->slice_count ? desc->slice_count : pt->texture.arrayLength);
            id<MTLTexture> view = nil;
            @try {
                if (desc->has_swizzle) {
                    MTLTextureSwizzleChannels sw = MTLTextureSwizzleChannelsMake(
                        (MTLTextureSwizzle)desc->swizzle[0], (MTLTextureSwizzle)desc->swizzle[1],
                        (MTLTextureSwizzle)desc->swizzle[2], (MTLTextureSwizzle)desc->swizzle[3]);
                    view = [pt->texture newTextureViewWithPixelFormat:fmt textureType:ttype levels:lvls slices:slcs swizzle:sw];
                } else {
                    view = [pt->texture newTextureViewWithPixelFormat:fmt textureType:ttype levels:lvls slices:slcs];
                }
            } @catch (NSException *ex) {
                gpu_diag_log("[vmia-gpu] texView exception: %s: %s\n", ex.name.UTF8String, ex.reason.UTF8String);
                view = nil;
            }
            if (!view) return NULL;
            HostMetalTexture *ht = calloc(1, sizeof(*ht));
            if (!ht) return NULL;
            ht->texture = view;
            ht->backing_buffer = pt->backing_buffer;
            ht->zero_copy_surface = pt->zero_copy_surface;
            if (ht->backing_buffer) ++ctx->fallback_surface_count;
            ht->guest_pixels_va = pt->guest_pixels_va;
            ht->pixels_size = pt->pixels_size;
            ht->width = (uint32_t)view.width;
            ht->height = (uint32_t)view.height;
            ht->bytes_per_row = pt->bytes_per_row;
            return ht;
        }
        if (!desc->width || !desc->height) return NULL;
        MTLTextureDescriptor *td = [MTLTextureDescriptor new];
        td.textureType = (MTLTextureType)desc->texture_type;
        td.pixelFormat = (MTLPixelFormat)desc->pixel_format;
        td.width = desc->width;
        td.height = desc->height;
        td.depth = desc->depth ? desc->depth : 1;
        td.mipmapLevelCount = desc->mipmap_level_count ? desc->mipmap_level_count : 1;
        td.sampleCount = desc->sample_count ? desc->sample_count : 1;
        td.arrayLength = desc->array_length ? desc->array_length : 1;
        int planar = is_planar_pixel_format(desc->pixel_format);
        MTLTextureUsage defaultUsage = (td.pixelFormat == MTLPixelFormatA8Unorm || desc->backing_buffer || planar)
            ? MTLTextureUsageShaderRead
            : (MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget);
        td.usage = (MTLTextureUsage)(desc->usage ? desc->usage : defaultUsage);
        if (!desc->backing_buffer && !planar && td.sampleCount <= 1 &&
            td.pixelFormat != MTLPixelFormatA8Unorm &&
            td.pixelFormat != MTLPixelFormatStencil8 &&
            td.pixelFormat != MTLPixelFormatDepth32Float &&
            td.pixelFormat != MTLPixelFormatDepth32Float_Stencil8)
            td.usage |= MTLTextureUsagePixelFormatView;
        if (desc->has_swizzle) {
            td.swizzle = MTLTextureSwizzleChannelsMake(
                (MTLTextureSwizzle)desc->swizzle[0], (MTLTextureSwizzle)desc->swizzle[1],
                (MTLTextureSwizzle)desc->swizzle[2], (MTLTextureSwizzle)desc->swizzle[3]);
        }
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> tex = nil;
        IOSurfaceRef host_surf = NULL;
        id<MTLBuffer> linear_fallback_backing = nil;
        if (desc->backing_buffer && gctx) {
            HostMetalBuffer *hb = kernel_gpu_lookup(gctx, desc->backing_buffer, VMIA_GPU_OBJ_BUFFER);
            if (hb && hb->buffer) {
                @try {
                    tex = [hb->buffer newTextureWithDescriptor:td
                                                        offset:(NSUInteger)desc->buffer_offset
                                                   bytesPerRow:desc->bytes_per_row];
                } @catch (NSException *ex) {
                    gpu_diag_log("[vmia-gpu] linearTex exception (fmt=%u %ux%u off=%llu bpr=%u bufLen=%llu): %s: %s\n",
                                 desc->pixel_format, desc->width, desc->height, (unsigned long long)desc->buffer_offset,
                                 desc->bytes_per_row, (unsigned long long)hb->length,
                                 ex.name.UTF8String, ex.reason.UTF8String);
                    tex = nil;
                }
                if (!tex) linear_fallback_backing = hb->buffer;
            }
        }
        if (!tex && desc->has_surface && planar) {
            host_surf = create_host_iosurface_for_desc(desc);
            if (host_surf) {
                td.usage = (MTLTextureUsage)(desc->usage ? desc->usage : MTLTextureUsageShaderRead);
                @try {
                    tex = [ctx->device newTextureWithDescriptor:td iosurface:host_surf plane:desc->surface_plane];
                } @catch (NSException *ex) {
                    gpu_diag_log("[vmia-gpu] iosurfaceTex exception (fmt=%u %ux%u plane=%u): %s: %s\n",
                                 desc->pixel_format, desc->width, desc->height, desc->surface_plane,
                                 ex.name.UTF8String, ex.reason.UTF8String);
                    tex = nil;
                }
                if (!tex) {
                    CFRelease(host_surf);
                    host_surf = NULL;
                }
            }
        }
        if (!tex) tex = [ctx->device newTextureWithDescriptor:td];
        if (!tex) {
            td.storageMode = MTLStorageModePrivate;
            tex = [ctx->device newTextureWithDescriptor:td];
        }
        if (!tex) {
            gpu_diag_log("[vmia-gpu] createTex failed: type=%u fmt=%u %ux%u usage=%#x backing=%u bpr=%u psize=%llu guest=%#llx\n",
                         desc->texture_type, desc->pixel_format, desc->width, desc->height,
                         desc->usage, desc->backing_buffer, desc->bytes_per_row,
                         (unsigned long long)desc->pixels_size, (unsigned long long)desc->guest_pixels_addr);
            return NULL;
        }
        size_t page = (size_t)getpagesize();
        id<MTLBuffer> backing = linear_fallback_backing;
        int zero_copy_surface = 0;
        uint32_t eff_bpr = desc->bytes_per_row ? desc->bytes_per_row : desc->width * 4;
        if (!backing && !host_surf && shared_pixels_host_va && desc->pixels_size &&
            ((uintptr_t)shared_pixels_host_va & (page - 1)) == 0 && (desc->pixels_size & (page - 1)) == 0) {
            backing = [ctx->device newBufferWithBytesNoCopy:shared_pixels_host_va
                                                     length:(NSUInteger)desc->pixels_size
                                                    options:MTLResourceStorageModeShared
                                                deallocator:nil];
        }
        if (!tex && backing && td.textureType == MTLTextureType2D &&
            td.mipmapLevelCount == 1 && td.arrayLength == 1 && td.sampleCount == 1 &&
            td.storageMode == MTLStorageModeShared &&
            (uint64_t)eff_bpr * desc->height <= desc->pixels_size) {
            NSUInteger align = [ctx->device minimumLinearTextureAlignmentForPixelFormat:td.pixelFormat];
            if (align && (eff_bpr % align) == 0) {
                @try {
                    tex = [backing newTextureWithDescriptor:td offset:0 bytesPerRow:eff_bpr];
                    if (tex) zero_copy_surface = 1;
                } @catch (NSException *ex) {
                    tex = nil;
                }
            }
        }
        if (!tex) tex = [ctx->device newTextureWithDescriptor:td];
        if (!tex) {
            td.storageMode = MTLStorageModePrivate;
            tex = [ctx->device newTextureWithDescriptor:td];
        }
        if (!tex) return NULL;
        HostMetalTexture *ht = calloc(1, sizeof(*ht));
        if (!ht) {
            if (host_surf) CFRelease(host_surf);
            return NULL;
        }
        ht->texture = tex;
        ht->backing_buffer = zero_copy_surface ? nil : backing;
        ht->zero_copy_surface = zero_copy_surface;
        if (ht->backing_buffer) ++ctx->fallback_surface_count;
        ht->iosurface = host_surf;
        ht->plane_count = desc->plane_count <= 4 ? desc->plane_count : 4u;
        for (uint32_t p = 0; p < ht->plane_count; ++p) ht->planes[p] = desc->planes[p];
        ht->guest_pixels_va = shared_pixels_host_va;
        ht->pixels_size = desc->pixels_size;
        ht->width = desc->width;
        ht->height = desc->height;
        ht->bytes_per_row = eff_bpr;
        if (ht->iosurface && ht->guest_pixels_va) sync_iosurface_from_guest(ht);
        return ht;
    }
}

enum { VMIA_LIB_CACHE_SLOTS = 512 };
typedef struct {
    uint64_t hash;
    size_t len;
    uint32_t language_version;
    uint32_t compile_flags;
    uint8_t *source;
    id<MTLLibrary> library;
} MetalLibCacheEntry;
static pthread_mutex_t g_lib_cache_lock = PTHREAD_MUTEX_INITIALIZER;
static MetalLibCacheEntry g_lib_cache[VMIA_LIB_CACHE_SLOTS];
static uint32_t g_lib_cache_next = 0;

static uint64_t fnv1a_64(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static void *metal_library_create_opts(void *vctx, const void *data, size_t size, int is_source,
                                       uint32_t language_version, uint32_t compile_flags) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx || !ctx->device || !data || !size) return NULL;
    @autoreleasepool {
        NSError *err = nil;
        id<MTLLibrary> lib = nil;
        uint64_t src_hash = 0;
        if (is_source) {
            src_hash = fnv1a_64(data, size);
            pthread_mutex_lock(&g_lib_cache_lock);
            for (uint32_t i = 0; i < VMIA_LIB_CACHE_SLOTS; ++i) {
                MetalLibCacheEntry *e = &g_lib_cache[i];
                if (e->library && e->hash == src_hash && e->len == size &&
                    e->language_version == language_version && e->compile_flags == compile_flags &&
                    e->source && memcmp(e->source, data, size) == 0) {
                    lib = e->library;
                    break;
                }
            }
            pthread_mutex_unlock(&g_lib_cache_lock);
            if (!lib) {
                NSString *src = [[NSString alloc] initWithBytes:data length:size encoding:NSUTF8StringEncoding];
                if (!src) return NULL;
                MTLCompileOptions *opts = nil;
                if (language_version || compile_flags) {
                    opts = [MTLCompileOptions new];
                    if (language_version) opts.languageVersion = (MTLLanguageVersion)language_version;
                    if (compile_flags & 1u) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                        opts.fastMathEnabled = (compile_flags & 2u) != 0;
#pragma clang diagnostic pop
                    }
                }
                lib = [ctx->device newLibraryWithSource:src options:opts error:&err];
                if (lib && size <= 512u * 1024u) {
                    uint8_t *copy = malloc(size);
                    if (copy) {
                        memcpy(copy, data, size);
                        pthread_mutex_lock(&g_lib_cache_lock);
                        uint32_t slot = g_lib_cache_next++ % VMIA_LIB_CACHE_SLOTS;
                        free(g_lib_cache[slot].source);
                        g_lib_cache[slot].hash = src_hash;
                        g_lib_cache[slot].len = size;
                        g_lib_cache[slot].language_version = language_version;
                        g_lib_cache[slot].compile_flags = compile_flags;
                        g_lib_cache[slot].source = copy;
                        g_lib_cache[slot].library = lib;
                        pthread_mutex_unlock(&g_lib_cache_lock);
                    }
                }
            }
        } else {
            dispatch_data_t dd = dispatch_data_create(data, size, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
            lib = [ctx->device newLibraryWithData:dd error:&err];
        }
        if (!lib) return NULL;
        HostMetalLibrary *hl = calloc(1, sizeof(*hl));
        if (!hl) return NULL;
        hl->library = lib;
        return hl;
    }
}

static void *metal_library_create(void *vctx, const void *data, size_t size, int is_source) {
    return metal_library_create_opts(vctx, data, size, is_source, 0, 0);
}

static int stitch_read_bytes(const uint8_t *buf, size_t size, size_t *pos, void *dst, size_t n) {
    if (*pos > size || n > size - *pos) return -1;
    if (n) memcpy(dst, buf + *pos, n);
    *pos += n;
    return 0;
}

static void *metal_stitched_library_create(void *vctx, const KernelGpuContext *gctx, const void *data, size_t size) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx || !ctx->device || !gctx || !data || size < sizeof(VmiaGpuStitchedHeader)) return NULL;
    @autoreleasepool {
        const uint8_t *buf = (const uint8_t *)data;
        size_t pos = 0;
        VmiaGpuStitchedHeader hdr;
        if (stitch_read_bytes(buf, size, &pos, &hdr, sizeof(hdr)) != 0) return NULL;
        if (hdr.magic != VMIA_GPU_STITCH_MAGIC || hdr.function_count > 65536u || hdr.graph_count > 4096u) return NULL;

        NSMutableArray<id<MTLFunction>> *funcs = [NSMutableArray arrayWithCapacity:hdr.function_count];
        for (uint32_t i = 0; i < hdr.function_count; ++i) {
            uint32_t fh = 0;
            if (stitch_read_bytes(buf, size, &pos, &fh, sizeof(fh)) != 0) return NULL;
            HostMetalFunction *hf = (HostMetalFunction *)kernel_gpu_lookup(gctx, fh, VMIA_GPU_OBJ_FUNCTION);
            if (!hf || !hf->function) return NULL;
            [funcs addObject:hf->function];
        }

        Class clsEarlyRet = NSClassFromString(@"MTLFunctionStitchingEarlyReturnNode");
        Class clsFuncSPI = NSClassFromString(@"MTLFunctionStitchingFunctionNodeSPI");
        Class clsTPIG = NSClassFromString(@"MTLFunctionStitchingBuiltinThreadPositionInGrid");
        Class clsTPITG = NSClassFromString(@"MTLFunctionStitchingBuiltinThreadPositionInThreadgroup");
        Class clsInBuf = NSClassFromString(@"MTLFunctionStitchingInputBuffer");
        Class clsInBufAddr = NSClassFromString(@"MTLFunctionStitchingInputBufferAddress");
        Class clsInTex = NSClassFromString(@"MTLFunctionStitchingInputTexture");
        Class clsInSamp = NSClassFromString(@"MTLFunctionStitchingInputSampler");
        Class clsInTG = NSClassFromString(@"MTLFunctionStitchingInputThreadgroup");
        Class clsInIB = NSClassFromString(@"MTLFunctionStitchingInputImageblock");
        Class clsGraphSPI = NSClassFromString(@"MTLFunctionStitchingGraphSPI");
        Class clsAttrKernel = NSClassFromString(@"MTLFunctionStitchingAttributeKernel");
        Class clsDescSPI = NSClassFromString(@"MTLStitchedLibraryDescriptorSPI");

        NSMutableArray<MTLFunctionStitchingGraph *> *graphs = [NSMutableArray arrayWithCapacity:hdr.graph_count];
        for (uint32_t gi = 0; gi < hdr.graph_count; ++gi) {
            VmiaGpuStitchedGraphHeader gh;
            if (stitch_read_bytes(buf, size, &pos, &gh, sizeof(gh)) != 0) return NULL;
            if (gh.name_len > 4096u || gh.total_node_count > 65536u || gh.graph_node_count > 65536u) return NULL;
            if (pos + gh.name_len > size) return NULL;
            NSString *gname = [[NSString alloc] initWithBytes:buf + pos length:gh.name_len encoding:NSUTF8StringEncoding];
            pos += gh.name_len;
            if (!gname) gname = @"";

            NSMutableArray *allNodes = [NSMutableArray arrayWithCapacity:gh.total_node_count];
            for (uint32_t ni = 0; ni < gh.total_node_count; ++ni) {
                VmiaGpuStitchedNodeHeader nh;
                if (stitch_read_bytes(buf, size, &pos, &nh, sizeof(nh)) != 0) return NULL;
                if (nh.name_len > 4096u || nh.arg_count > 1024u || nh.ctrl_dep_count > 1024u) return NULL;
                if (pos + nh.name_len > size) return NULL;
                NSString *nname = nh.name_len
                    ? [[NSString alloc] initWithBytes:buf + pos length:nh.name_len encoding:NSUTF8StringEncoding]
                    : @"";
                pos += nh.name_len;

                NSMutableArray *args = [NSMutableArray arrayWithCapacity:nh.arg_count];
                for (uint32_t ai = 0; ai < nh.arg_count; ++ai) {
                    uint32_t idx = 0;
                    if (stitch_read_bytes(buf, size, &pos, &idx, sizeof(idx)) != 0 || idx >= ni) return NULL;
                    [args addObject:allNodes[idx]];
                }
                NSMutableArray *ctrlDeps = [NSMutableArray arrayWithCapacity:nh.ctrl_dep_count];
                for (uint32_t ci = 0; ci < nh.ctrl_dep_count; ++ci) {
                    uint32_t idx = 0;
                    if (stitch_read_bytes(buf, size, &pos, &idx, sizeof(idx)) != 0 || idx >= ni) return NULL;
                    [ctrlDeps addObject:allNodes[idx]];
                }

                id node = nil;
                switch (nh.kind) {
                case VMIA_GPU_STITCH_NODE_FUNCTION:
                    node = [[MTLFunctionStitchingFunctionNode alloc] initWithName:nname arguments:args controlDependencies:ctrlDeps];
                    break;
                case VMIA_GPU_STITCH_NODE_EARLY_RETURN:
                    if (clsEarlyRet) {
                        id cond = args.count ? args[0] : nil;
                        node = ((id (*)(id, SEL, id, id))objc_msgSend)([clsEarlyRet alloc],
                            sel_registerName("initWithCondition:controlDependencies:"), cond, ctrlDeps);
                    }
                    break;
                case VMIA_GPU_STITCH_NODE_FUNCTION_SPI:
                    if (clsFuncSPI) {
                        BOOL er = (nh.flags & VMIA_GPU_STITCH_NODE_IS_EARLY_RETURN) != 0;
                        node = ((id (*)(id, SEL, id, id, id, BOOL))objc_msgSend)([clsFuncSPI alloc],
                            sel_registerName("initWithName:arguments:controlDependencies:isEarlyReturn:"),
                            nname, args, ctrlDeps, er);
                    }
                    break;
                case VMIA_GPU_STITCH_NODE_INPUT:
                    node = [[MTLFunctionStitchingInputNode alloc] initWithArgumentIndex:(NSUInteger)nh.value0];
                    break;
                case VMIA_GPU_STITCH_NODE_BUILTIN_TPIG:
                    if (clsTPIG) node = [clsTPIG new];
                    break;
                case VMIA_GPU_STITCH_NODE_BUILTIN_TPITG:
                    if (clsTPITG) node = [clsTPITG new];
                    break;
                case VMIA_GPU_STITCH_NODE_INPUT_BUFFER:
                    if (clsInBuf)
                        node = ((id (*)(id, SEL, NSUInteger))objc_msgSend)([clsInBuf alloc],
                            sel_registerName("initWithBindIndex:"), (NSUInteger)nh.value0);
                    break;
                case VMIA_GPU_STITCH_NODE_INPUT_BUFFER_ADDR:
                    if (clsInBufAddr)
                        node = ((id (*)(id, SEL, NSUInteger, NSUInteger, BOOL))objc_msgSend)([clsInBufAddr alloc],
                            sel_registerName("initWithBindIndex:byteOffset:dereference:"),
                            (NSUInteger)nh.value0, (NSUInteger)nh.value1,
                            (nh.flags & VMIA_GPU_STITCH_NODE_DEREF) != 0);
                    break;
                case VMIA_GPU_STITCH_NODE_INPUT_TEXTURE:
                    if (clsInTex)
                        node = ((id (*)(id, SEL, NSUInteger))objc_msgSend)([clsInTex alloc],
                            sel_registerName("initWithBindIndex:"), (NSUInteger)nh.value0);
                    break;
                case VMIA_GPU_STITCH_NODE_INPUT_SAMPLER:
                    if (clsInSamp)
                        node = ((id (*)(id, SEL, NSUInteger))objc_msgSend)([clsInSamp alloc],
                            sel_registerName("initWithBindIndex:"), (NSUInteger)nh.value0);
                    break;
                case VMIA_GPU_STITCH_NODE_INPUT_THREADGROUP:
                    if (clsInTG)
                        node = ((id (*)(id, SEL, NSUInteger))objc_msgSend)([clsInTG alloc],
                            sel_registerName("initWithBindIndex:"), (NSUInteger)nh.value0);
                    break;
                case VMIA_GPU_STITCH_NODE_INPUT_IMAGEBLOCK:
                    if (clsInIB)
                        node = ((id (*)(id, SEL, NSUInteger))objc_msgSend)([clsInIB alloc],
                            sel_registerName("initWithBindIndex:"), (NSUInteger)nh.value0);
                    break;
                default:
                    return NULL;
                }
                if (!node) return NULL;
                [allNodes addObject:node];
            }

            NSMutableArray<MTLFunctionStitchingFunctionNode *> *graphNodes = [NSMutableArray arrayWithCapacity:gh.graph_node_count];
            for (uint32_t k = 0; k < gh.graph_node_count; ++k) {
                uint32_t idx = 0;
                if (stitch_read_bytes(buf, size, &pos, &idx, sizeof(idx)) != 0 || idx >= gh.total_node_count) return NULL;
                [graphNodes addObject:allNodes[idx]];
            }

            MTLFunctionStitchingFunctionNode *outNode = nil;
            if (gh.output_node_index >= 0) {
                if ((uint32_t)gh.output_node_index >= gh.total_node_count) return NULL;
                outNode = allNodes[(uint32_t)gh.output_node_index];
            }

            NSMutableArray *attrs = [NSMutableArray array];
            if (gh.attr_mask & VMIA_GPU_STITCH_ATTR_ALWAYS_INLINE) {
                [attrs addObject:[MTLFunctionStitchingAttributeAlwaysInline new]];
            }
            if ((gh.attr_mask & VMIA_GPU_STITCH_ATTR_KERNEL) && clsAttrKernel) {
                [attrs addObject:[clsAttrKernel new]];
            }

            MTLFunctionStitchingGraph *graph = ((gh.flags & VMIA_GPU_STITCH_GRAPH_SPI) && clsGraphSPI)
                ? [clsGraphSPI new]
                : [MTLFunctionStitchingGraph new];
            graph.functionName = gname;
            graph.nodes = graphNodes;
            graph.outputNode = outNode;
            graph.attributes = attrs;
            [graphs addObject:graph];
        }

        MTLStitchedLibraryDescriptor *desc = ((hdr.flags & VMIA_GPU_STITCH_DESC_SPI) && clsDescSPI)
            ? [clsDescSPI new]
            : [MTLStitchedLibraryDescriptor new];
        desc.options = (MTLStitchedLibraryOptions)hdr.options;
        desc.functions = funcs;
        desc.functionGraphs = graphs;

        NSError *err = nil;
        id<MTLLibrary> lib = [ctx->device newLibraryWithStitchedDescriptor:desc error:&err];
        if (!lib) {
            gpu_diag_log("vmia-metal: newLibraryWithStitchedDescriptor failed: %s\n",
                         err ? err.localizedDescription.UTF8String : "(nil)");
            return NULL;
        }
        HostMetalLibrary *hl = calloc(1, sizeof(*hl));
        if (!hl) return NULL;
        hl->library = lib;
        return hl;
    }
}

static int metal_library_get_functions(void *vctx, void *lib_obj, char *out_buf, size_t out_cap, size_t *out_len) {
    (void)vctx;
    HostMetalLibrary *hl = (HostMetalLibrary *)lib_obj;
    if (!hl || !hl->library || !out_buf || !out_cap || !out_len) return -1;
    @autoreleasepool {
        NSArray<NSString *> *names = [hl->library functionNames];
        size_t pos = 0;
        for (NSString *n in names) {
            const char *utf8 = n.UTF8String;
            if (!utf8) continue;
            size_t len = strlen(utf8) + 1;
            if (pos + len > out_cap) break;
            memcpy(out_buf + pos, utf8, len);
            pos += len;
        }
        *out_len = pos;
        return 0;
    }
}

static void *metal_function_create(void *vctx, const KernelGpuContext *gctx,
                                   const VmiaGpuFunctionDesc *desc, size_t desc_bytes,
                                   uint32_t *out_func_type) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx || !ctx->device || !gctx || !desc || desc_bytes < sizeof(*desc)) return NULL;
    HostMetalLibrary *hl = kernel_gpu_lookup(gctx, desc->library, VMIA_GPU_OBJ_LIBRARY);
    if (!hl || !hl->library) return NULL;
    char fname[VMIA_GPU_NAME_MAX];
    char sname[VMIA_GPU_NAME_MAX];
    memcpy(fname, desc->name, sizeof(fname));
    fname[VMIA_GPU_NAME_MAX - 1] = '\0';
    memcpy(sname, desc->specialized_name, sizeof(sname));
    sname[VMIA_GPU_NAME_MAX - 1] = '\0';
    if (!fname[0]) return NULL;
    @autoreleasepool {
        NSString *ns = [NSString stringWithUTF8String:fname];
        if (!ns) return NULL;
        id<MTLFunction> fn = nil;
        NSError *err = nil;
        MTLFunctionConstantValues *cv = nil;
        uint32_t cc = desc->const_count;
        if (cc > 0 && sizeof(*desc) + (size_t)cc * sizeof(VmiaGpuFuncConst) <= desc_bytes) {
            cv = [MTLFunctionConstantValues new];
            const VmiaGpuFuncConst *consts = (const VmiaGpuFuncConst *)((const uint8_t *)desc + sizeof(*desc));
            for (uint32_t i = 0; i < cc; ++i) {
                VmiaGpuFuncConst c;
                memcpy(&c, &consts[i], sizeof(c));
                c.name[sizeof(c.name) - 1] = '\0';
                if (c.is_named && c.name[0]) {
                    NSString *cn = [NSString stringWithUTF8String:c.name];
                    if (cn) [cv setConstantValue:c.data type:(MTLDataType)c.data_type withName:cn];
                } else {
                    [cv setConstantValue:c.data type:(MTLDataType)c.data_type atIndex:c.index];
                }
            }
        }
        if (sname[0] || desc->options) {
            MTLFunctionDescriptor *fd = [MTLFunctionDescriptor functionDescriptor];
            fd.name = ns;
            if (sname[0]) fd.specializedName = [NSString stringWithUTF8String:sname];
            if (cv) fd.constantValues = cv;
            fd.options = (MTLFunctionOptions)desc->options;
            @try {
                fn = [hl->library newFunctionWithDescriptor:fd error:&err];
            } @catch (NSException *ex) {
                (void)ex;
                fn = nil;
            }
        }
        if (!fn && cv) {
            @try {
                fn = [hl->library newFunctionWithName:ns constantValues:cv error:&err];
            } @catch (NSException *ex) {
                (void)ex;
                fn = nil;
            }
        }
        if (!fn) {
            fn = [hl->library newFunctionWithName:ns];
        }
        if (!fn) return NULL;
        if (out_func_type) *out_func_type = (uint32_t)fn.functionType;
        HostMetalFunction *hf = calloc(1, sizeof(*hf));
        if (!hf) return NULL;
        hf->function = fn;
        return hf;
    }
}

static void *metal_render_pipeline_create(void *vctx, const KernelGpuContext *gctx,
                                          const VmiaGpuRenderPipelineDesc *desc) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx || !ctx->device || !gctx || !desc) return NULL;
    @autoreleasepool {
        MTLRenderPipelineDescriptor *rpd = [MTLRenderPipelineDescriptor new];
        if (desc->vertex_function_handle) {
            HostMetalFunction *vf = kernel_gpu_lookup(gctx, desc->vertex_function_handle, VMIA_GPU_OBJ_FUNCTION);
            if (!vf || !vf->function) return NULL;
            rpd.vertexFunction = vf->function;
        } else if (desc->vertex_library && desc->vertex_function[0]) {
            HostMetalLibrary *vlib = kernel_gpu_lookup(gctx, desc->vertex_library, VMIA_GPU_OBJ_LIBRARY);
            if (!vlib || !vlib->library) return NULL;
            NSString *vname = [NSString stringWithUTF8String:desc->vertex_function];
            rpd.vertexFunction = [vlib->library newFunctionWithName:vname];
            if (!rpd.vertexFunction) return NULL;
        }
        if (desc->fragment_function_handle) {
            HostMetalFunction *ff = kernel_gpu_lookup(gctx, desc->fragment_function_handle, VMIA_GPU_OBJ_FUNCTION);
            if (!ff || !ff->function) return NULL;
            rpd.fragmentFunction = ff->function;
        } else if (desc->fragment_library && desc->fragment_function[0]) {
            HostMetalLibrary *flib = kernel_gpu_lookup(gctx, desc->fragment_library, VMIA_GPU_OBJ_LIBRARY);
            if (!flib || !flib->library) return NULL;
            NSString *fname = [NSString stringWithUTF8String:desc->fragment_function];
            rpd.fragmentFunction = [flib->library newFunctionWithName:fname];
            if (!rpd.fragmentFunction) return NULL;
        }
        uint32_t cc = desc->color_count;
        if (cc > VMIA_GPU_MAX_COLOR_ATTACHMENTS) cc = VMIA_GPU_MAX_COLOR_ATTACHMENTS;
        for (uint32_t i = 0; i < cc; ++i) {
            if (!desc->colors[i].pixel_format) continue;
            MTLRenderPipelineColorAttachmentDescriptor *ca = rpd.colorAttachments[i];
            ca.pixelFormat = (MTLPixelFormat)desc->colors[i].pixel_format;
            ca.blendingEnabled = desc->colors[i].blending_enabled != 0;
            if (ca.blendingEnabled) {
                ca.rgbBlendOperation = (MTLBlendOperation)desc->colors[i].rgb_blend_op;
                ca.alphaBlendOperation = (MTLBlendOperation)desc->colors[i].alpha_blend_op;
                ca.sourceRGBBlendFactor = (MTLBlendFactor)desc->colors[i].src_rgb_factor;
                ca.destinationRGBBlendFactor = (MTLBlendFactor)desc->colors[i].dst_rgb_factor;
                ca.sourceAlphaBlendFactor = (MTLBlendFactor)desc->colors[i].src_alpha_factor;
                ca.destinationAlphaBlendFactor = (MTLBlendFactor)desc->colors[i].dst_alpha_factor;
            }
            ca.writeMask = (MTLColorWriteMask)desc->colors[i].write_mask;
        }
        if (desc->depth_format) rpd.depthAttachmentPixelFormat = (MTLPixelFormat)desc->depth_format;
        if (desc->stencil_format) rpd.stencilAttachmentPixelFormat = (MTLPixelFormat)desc->stencil_format;
        if (desc->sample_count > 1) rpd.rasterSampleCount = desc->sample_count;
        if (desc->input_primitive_topology) rpd.inputPrimitiveTopology = (MTLPrimitiveTopologyClass)desc->input_primitive_topology;
        rpd.alphaToCoverageEnabled = desc->alpha_to_coverage != 0;
        rpd.alphaToOneEnabled = desc->alpha_to_one != 0;
        if (desc->rasterization_enabled != 0) rpd.rasterizationEnabled = (desc->rasterization_enabled == 1u);
        if (desc->max_tessellation_factor > 0) rpd.maxTessellationFactor = desc->max_tessellation_factor;
        if (desc->tessellation_factor_scale_enabled) rpd.tessellationFactorScaleEnabled = YES;
        if (desc->tessellation_factor_format) rpd.tessellationFactorFormat = (MTLTessellationFactorFormat)desc->tessellation_factor_format;
        if (desc->tessellation_control_point_index_type) rpd.tessellationControlPointIndexType = (MTLTessellationControlPointIndexType)desc->tessellation_control_point_index_type;
        if (desc->tessellation_factor_step_function) rpd.tessellationFactorStepFunction = (MTLTessellationFactorStepFunction)desc->tessellation_factor_step_function;
        if (desc->tessellation_output_winding_order) rpd.tessellationOutputWindingOrder = (MTLWinding)desc->tessellation_output_winding_order;
        if (desc->tessellation_partition_mode) rpd.tessellationPartitionMode = (MTLTessellationPartitionMode)desc->tessellation_partition_mode;
        if (desc->max_vertex_amplification_count > 1) rpd.maxVertexAmplificationCount = desc->max_vertex_amplification_count;
        if (desc->support_icb) rpd.supportIndirectCommandBuffers = YES;
        if (desc->vertex_attr_count > 0 || desc->vertex_layout_count > 0) {
            MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
            uint32_t ac = desc->vertex_attr_count < 16 ? desc->vertex_attr_count : 16;
            for (uint32_t i = 0; i < ac; ++i) {
                uint32_t idx = desc->vertex_attrs[i].index;
                if (idx >= 31) continue;
                vd.attributes[idx].format = (MTLVertexFormat)desc->vertex_attrs[i].format;
                vd.attributes[idx].offset = desc->vertex_attrs[i].offset;
                vd.attributes[idx].bufferIndex = desc->vertex_attrs[i].buffer_index;
            }
            uint32_t lc = desc->vertex_layout_count < 16 ? desc->vertex_layout_count : 16;
            for (uint32_t i = 0; i < lc; ++i) {
                uint32_t idx = desc->vertex_layouts[i].index;
                if (idx >= 31) continue;
                vd.layouts[idx].stride = desc->vertex_layouts[i].stride;
                vd.layouts[idx].stepFunction = (MTLVertexStepFunction)desc->vertex_layouts[i].step_function;
                vd.layouts[idx].stepRate = desc->vertex_layouts[i].step_rate;
            }
            rpd.vertexDescriptor = vd;
        }
        if (desc->linked_function_count > 0) {
            NSMutableArray<id<MTLFunction>> *visFns = [NSMutableArray array];
            NSMutableArray<id<MTLFunction>> *privFns = [NSMutableArray array];
            uint32_t lfc = desc->linked_function_count < 16 ? desc->linked_function_count : 16;
            for (uint32_t i = 0; i < lfc; ++i) {
                HostMetalFunction *hf = kernel_gpu_lookup(gctx, desc->linked_functions[i], VMIA_GPU_OBJ_FUNCTION);
                if (!hf || !hf->function) continue;
                if (desc->linked_is_private_mask & (1u << i)) [privFns addObject:hf->function];
                else [visFns addObject:hf->function];
            }
            if (visFns.count > 0 || privFns.count > 0) {
                MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
                if (visFns.count > 0) lf.functions = visFns;
                if (privFns.count > 0) lf.privateFunctions = privFns;
                rpd.fragmentLinkedFunctions = lf;
                rpd.vertexLinkedFunctions = lf;
            }
        }
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = nil;
        @try {
            pso = [ctx->device newRenderPipelineStateWithDescriptor:rpd error:&err];
        } @catch (NSException *ex) {
            fprintf(stderr, "[vmia-gpu] rpso exception: %s: %s\n",
                    ex.name.UTF8String, ex.reason.UTF8String);
            fflush(stderr);
            pso = nil;
        }
        if (!pso) {
            if (err) {
                fprintf(stderr, "[vmia-gpu] rpso error: %s\n", err.localizedDescription.UTF8String);
                fflush(stderr);
            }
            return NULL;
        }
        HostMetalRenderPipeline *hp = calloc(1, sizeof(*hp));
        if (!hp) return NULL;
        hp->state = pso;
        return hp;
    }
}

static void *metal_tile_pipeline_create(void *vctx, const KernelGpuContext *gctx,
                                        const VmiaGpuTilePipelineDesc *desc,
                                        VmiaGpuPipelineInfo *out_info) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx || !ctx->device || !gctx || !desc) return NULL;
    @autoreleasepool {
        id<MTLFunction> fn = nil;
        if (desc->tile_function_handle) {
            HostMetalFunction *hf = kernel_gpu_lookup(gctx, desc->tile_function_handle, VMIA_GPU_OBJ_FUNCTION);
            if (hf) fn = hf->function;
        } else if (desc->tile_library && desc->tile_function[0]) {
            HostMetalLibrary *lib = kernel_gpu_lookup(gctx, desc->tile_library, VMIA_GPU_OBJ_LIBRARY);
            if (lib && lib->library) {
                NSString *name = [NSString stringWithUTF8String:desc->tile_function];
                fn = [lib->library newFunctionWithName:name];
            }
        }
        if (!fn) return NULL;
        MTLTileRenderPipelineDescriptor *tpd = [MTLTileRenderPipelineDescriptor new];
        tpd.tileFunction = fn;
        uint32_t cc = desc->color_count;
        if (cc > VMIA_GPU_MAX_COLOR_ATTACHMENTS) cc = VMIA_GPU_MAX_COLOR_ATTACHMENTS;
        for (uint32_t i = 0; i < cc; ++i) {
            if (desc->color_formats[i])
                tpd.colorAttachments[i].pixelFormat = (MTLPixelFormat)desc->color_formats[i];
        }
        if (desc->sample_count > 1) tpd.rasterSampleCount = desc->sample_count;
        tpd.threadgroupSizeMatchesTileSize = desc->threadgroup_size_matches_tile_size != 0;
        if (desc->max_total_threads) tpd.maxTotalThreadsPerThreadgroup = desc->max_total_threads;
        if (desc->linked_function_count > 0) {
            NSMutableArray<id<MTLFunction>> *visFns = [NSMutableArray array];
            NSMutableArray<id<MTLFunction>> *privFns = [NSMutableArray array];
            uint32_t lfc = desc->linked_function_count < 16 ? desc->linked_function_count : 16;
            for (uint32_t i = 0; i < lfc; ++i) {
                HostMetalFunction *hf = kernel_gpu_lookup(gctx, desc->linked_functions[i], VMIA_GPU_OBJ_FUNCTION);
                if (!hf || !hf->function) continue;
                if (desc->linked_is_private_mask & (1u << i)) [privFns addObject:hf->function];
                else [visFns addObject:hf->function];
            }
            if (visFns.count > 0 || privFns.count > 0) {
                MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
                if (visFns.count > 0) lf.functions = visFns;
                if (privFns.count > 0) lf.privateFunctions = privFns;
                tpd.linkedFunctions = lf;
            }
        }
        NSError *err = nil;
        id<MTLRenderPipelineState> pso = nil;
        @try {
            pso = [ctx->device newRenderPipelineStateWithTileDescriptor:tpd options:MTLPipelineOptionNone reflection:nil error:&err];
        } @catch (NSException *ex) {
            (void)ex;
            pso = nil;
        }
        if (!pso) return NULL;
        if (out_info) {
            out_info->max_total_threads = (uint32_t)pso.maxTotalThreadsPerThreadgroup;
            out_info->thread_execution_width = 32;
            out_info->static_tg_mem_or_imageblock = (uint32_t)pso.imageblockSampleLength;
        }
        HostMetalRenderPipeline *hp = calloc(1, sizeof(*hp));
        if (!hp) return NULL;
        hp->state = pso;
        return hp;
    }
}

static void metal_pipeline_get_info(void *vctx, uint32_t kind, void *pso_obj, VmiaGpuPipelineInfo *out_info) {
    (void)vctx;
    if (!pso_obj || !out_info) return;
    memset(out_info, 0, sizeof(*out_info));
    @autoreleasepool {
        if (kind == VMIA_GPU_OBJ_COMPUTE_PIPELINE) {
            HostMetalComputePipeline *hp = (HostMetalComputePipeline *)pso_obj;
            if (hp->state) {
                out_info->max_total_threads = (uint32_t)hp->state.maxTotalThreadsPerThreadgroup;
                out_info->thread_execution_width = (uint32_t)hp->state.threadExecutionWidth;
                out_info->static_tg_mem_or_imageblock = (uint32_t)hp->state.staticThreadgroupMemoryLength;
            }
        } else if (kind == VMIA_GPU_OBJ_RENDER_PIPELINE) {
            HostMetalRenderPipeline *hp = (HostMetalRenderPipeline *)pso_obj;
            if (hp->state) {
                out_info->max_total_threads = (uint32_t)hp->state.maxTotalThreadsPerThreadgroup;
                out_info->thread_execution_width = 32;
                out_info->static_tg_mem_or_imageblock = (uint32_t)hp->state.imageblockSampleLength;
            }
        }
    }
}

static void *metal_compute_pipeline_create(void *vctx, const KernelGpuContext *gctx,
                                           const VmiaGpuComputePipelineDesc *desc) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx || !ctx->device || !gctx || !desc) return NULL;
    @autoreleasepool {
        id<MTLFunction> fn = nil;
        if (desc->function_handle) {
            HostMetalFunction *hf = kernel_gpu_lookup(gctx, desc->function_handle, VMIA_GPU_OBJ_FUNCTION);
            if (hf) fn = hf->function;
        } else if (desc->library && desc->function_name[0]) {
            HostMetalLibrary *lib = kernel_gpu_lookup(gctx, desc->library, VMIA_GPU_OBJ_LIBRARY);
            if (lib && lib->library) {
                NSString *name = [NSString stringWithUTF8String:desc->function_name];
                fn = [lib->library newFunctionWithName:name];
            }
        }
        if (!fn) return NULL;
        NSError *err = nil;
        id<MTLComputePipelineState> pso = nil;
        @try {
            if (desc->threadgroup_size_is_multiple || desc->max_total_threads ||
                desc->linked_function_count > 0 || desc->stage_attr_count > 0 || desc->stage_layout_count > 0) {
                MTLComputePipelineDescriptor *cpd = [MTLComputePipelineDescriptor new];
                cpd.computeFunction = fn;
                cpd.threadGroupSizeIsMultipleOfThreadExecutionWidth = desc->threadgroup_size_is_multiple != 0;
                if (desc->max_total_threads) cpd.maxTotalThreadsPerThreadgroup = desc->max_total_threads;
                if (desc->stage_attr_count > 0 || desc->stage_layout_count > 0) {
                    MTLStageInputOutputDescriptor *sid = [MTLStageInputOutputDescriptor stageInputOutputDescriptor];
                    uint32_t ac = desc->stage_attr_count < 16 ? desc->stage_attr_count : 16;
                    for (uint32_t i = 0; i < ac; ++i) {
                        uint32_t idx = desc->stage_attrs[i].index;
                        if (idx >= 31) continue;
                        sid.attributes[idx].format = (MTLAttributeFormat)desc->stage_attrs[i].format;
                        sid.attributes[idx].offset = desc->stage_attrs[i].offset;
                        sid.attributes[idx].bufferIndex = desc->stage_attrs[i].buffer_index;
                    }
                    uint32_t lc = desc->stage_layout_count < 16 ? desc->stage_layout_count : 16;
                    for (uint32_t i = 0; i < lc; ++i) {
                        uint32_t idx = desc->stage_layouts[i].index;
                        if (idx >= 31) continue;
                        sid.layouts[idx].stride = desc->stage_layouts[i].stride;
                        sid.layouts[idx].stepFunction = (MTLStepFunction)desc->stage_layouts[i].step_function;
                        sid.layouts[idx].stepRate = desc->stage_layouts[i].step_rate;
                    }
                    sid.indexType = (MTLIndexType)desc->stage_index_type;
                    sid.indexBufferIndex = desc->stage_index_buffer_index;
                    cpd.stageInputDescriptor = sid;
                }
                if (desc->linked_function_count > 0) {
                    NSMutableArray<id<MTLFunction>> *visFns = [NSMutableArray array];
                    NSMutableArray<id<MTLFunction>> *privFns = [NSMutableArray array];
                    uint32_t lfc = desc->linked_function_count < 16 ? desc->linked_function_count : 16;
                    for (uint32_t i = 0; i < lfc; ++i) {
                        HostMetalFunction *hf = kernel_gpu_lookup(gctx, desc->linked_functions[i], VMIA_GPU_OBJ_FUNCTION);
                        if (!hf || !hf->function) continue;
                        if (desc->linked_is_private_mask & (1u << i)) [privFns addObject:hf->function];
                        else [visFns addObject:hf->function];
                    }
                    if (visFns.count > 0 || privFns.count > 0) {
                        MTLLinkedFunctions *lf = [MTLLinkedFunctions linkedFunctions];
                        if (visFns.count > 0) lf.functions = visFns;
                        if (privFns.count > 0) lf.privateFunctions = privFns;
                        cpd.linkedFunctions = lf;
                    }
                }
                pso = [ctx->device newComputePipelineStateWithDescriptor:cpd options:MTLPipelineOptionNone reflection:nil error:&err];
            } else {
                pso = [ctx->device newComputePipelineStateWithFunction:fn error:&err];
            }
        } @catch (NSException *ex) {
            (void)ex;
            pso = nil;
        }
        if (!pso) return NULL;
        HostMetalComputePipeline *hp = calloc(1, sizeof(*hp));
        if (!hp) return NULL;
        hp->state = pso;
        return hp;
    }
}

static void *metal_sampler_create(void *vctx, const VmiaGpuSamplerDesc *desc) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx || !ctx->device || !desc) return NULL;
    @autoreleasepool {
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = (MTLSamplerMinMagFilter)desc->min_filter;
        sd.magFilter = (MTLSamplerMinMagFilter)desc->mag_filter;
        sd.mipFilter = (MTLSamplerMipFilter)desc->mip_filter;
        sd.sAddressMode = (MTLSamplerAddressMode)desc->s_address;
        sd.tAddressMode = (MTLSamplerAddressMode)desc->t_address;
        sd.rAddressMode = (MTLSamplerAddressMode)desc->r_address;
        sd.maxAnisotropy = desc->max_anisotropy ? desc->max_anisotropy : 1;
        sd.normalizedCoordinates = desc->normalized_coords != 0;
        if (desc->has_lod_clamp) {
            sd.lodMinClamp = desc->lod_min_clamp;
            sd.lodMaxClamp = desc->lod_max_clamp;
        }
        sd.lodAverage = desc->lod_average != 0;
        if (desc->compare_function <= 7u) sd.compareFunction = (MTLCompareFunction)desc->compare_function;
        if (desc->border_color <= 2u) sd.borderColor = (MTLSamplerBorderColor)desc->border_color;
        id<MTLSamplerState> ss = [ctx->device newSamplerStateWithDescriptor:sd];
        if (!ss) return NULL;
        HostMetalSampler *hs = calloc(1, sizeof(*hs));
        if (!hs) return NULL;
        hs->state = ss;
        return hs;
    }
}

static void *metal_depth_stencil_create(void *vctx, const VmiaGpuDepthStencilDesc *desc) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx || !ctx->device || !desc) return NULL;
    @autoreleasepool {
        MTLDepthStencilDescriptor *dsd = [MTLDepthStencilDescriptor new];
        dsd.depthCompareFunction = (desc->depth_compare <= 7u) ? (MTLCompareFunction)desc->depth_compare : MTLCompareFunctionAlways;
        dsd.depthWriteEnabled = desc->depth_write_enabled != 0;
        if (desc->front_stencil.enabled) {
            MTLStencilDescriptor *s = [MTLStencilDescriptor new];
            s.stencilCompareFunction = (MTLCompareFunction)desc->front_stencil.stencil_compare;
            s.stencilFailureOperation = (MTLStencilOperation)desc->front_stencil.stencil_failure_op;
            s.depthFailureOperation = (MTLStencilOperation)desc->front_stencil.depth_failure_op;
            s.depthStencilPassOperation = (MTLStencilOperation)desc->front_stencil.depth_stencil_pass_op;
            s.readMask = desc->front_stencil.read_mask;
            s.writeMask = desc->front_stencil.write_mask;
            dsd.frontFaceStencil = s;
        }
        if (desc->back_stencil.enabled) {
            MTLStencilDescriptor *s = [MTLStencilDescriptor new];
            s.stencilCompareFunction = (MTLCompareFunction)desc->back_stencil.stencil_compare;
            s.stencilFailureOperation = (MTLStencilOperation)desc->back_stencil.stencil_failure_op;
            s.depthFailureOperation = (MTLStencilOperation)desc->back_stencil.depth_failure_op;
            s.depthStencilPassOperation = (MTLStencilOperation)desc->back_stencil.depth_stencil_pass_op;
            s.readMask = desc->back_stencil.read_mask;
            s.writeMask = desc->back_stencil.write_mask;
            dsd.backFaceStencil = s;
        }
        id<MTLDepthStencilState> dss = [ctx->device newDepthStencilStateWithDescriptor:dsd];
        if (!dss) return NULL;
        HostMetalDepthStencil *hds = calloc(1, sizeof(*hds));
        if (!hds) return NULL;
        hds->state = dss;
        return hds;
    }
}

static void *metal_fence_create(void *vctx) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx || !ctx->device) return NULL;
    @autoreleasepool {
        id<MTLFence> f = [ctx->device newFence];
        if (!f) return NULL;
        HostMetalFence *hf = calloc(1, sizeof(*hf));
        if (!hf) return NULL;
        hf->fence = f;
        return hf;
    }
}

static void *metal_event_create(void *vctx, int is_shared) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx || !ctx->device) return NULL;
    @autoreleasepool {
        id<MTLEvent> ev = is_shared ? (id<MTLEvent>)[ctx->device newSharedEvent] : [ctx->device newEvent];
        if (!ev) return NULL;
        HostMetalEvent *he = calloc(1, sizeof(*he));
        if (!he) return NULL;
        he->event = ev;
        he->is_shared = is_shared;
        return he;
    }
}

static int metal_event_op(void *vctx, void *event_obj, uint32_t op_kind, uint64_t value, uint64_t timeout_ms, uint64_t *out_val) {
    (void)vctx;
    HostMetalEvent *he = (HostMetalEvent *)event_obj;
    if (!he || !he->event) return -1;
    if (!he->is_shared) {
        if (out_val) *out_val = 0;
        return 0;
    }
    @autoreleasepool {
        id<MTLSharedEvent> se = (id<MTLSharedEvent>)he->event;
        if (op_kind == 0) {
            if (out_val) *out_val = se.signaledValue;
            return 0;
        } else if (op_kind == 1) {
            se.signaledValue = value;
            if (out_val) *out_val = value;
            return 0;
        } else if (op_kind == 2) {
            BOOL ok = [se waitUntilSignaledValue:value timeoutMS:timeout_ms];
            if (out_val) *out_val = ok ? 1u : 0u;
            return 0;
        }
        return -1;
    }
}

static void *metal_vft_create(void *vctx, const KernelGpuContext *gctx, uint32_t pso_handle, uint32_t pso_kind, uint32_t func_count) {
    (void)vctx;
    if (!gctx || !pso_handle || !func_count) return NULL;
    @autoreleasepool {
        MTLVisibleFunctionTableDescriptor *vd = [MTLVisibleFunctionTableDescriptor visibleFunctionTableDescriptor];
        vd.functionCount = func_count;
        id<MTLVisibleFunctionTable> tbl = nil;
        @try {
            if (pso_kind == VMIA_GPU_OBJ_COMPUTE_PIPELINE) {
                HostMetalComputePipeline *hp = kernel_gpu_lookup(gctx, pso_handle, VMIA_GPU_OBJ_COMPUTE_PIPELINE);
                if (hp && hp->state) tbl = [hp->state newVisibleFunctionTableWithDescriptor:vd];
            } else if (pso_kind == VMIA_GPU_OBJ_RENDER_PIPELINE) {
                HostMetalRenderPipeline *hp = kernel_gpu_lookup(gctx, pso_handle, VMIA_GPU_OBJ_RENDER_PIPELINE);
                if (hp && hp->state) tbl = [hp->state newVisibleFunctionTableWithDescriptor:vd stage:MTLRenderStageFragment];
            }
        } @catch (NSException *ex) { (void)ex; tbl = nil; }
        if (!tbl) return NULL;
        HostMetalVft *hv = calloc(1, sizeof(*hv));
        if (!hv) return NULL;
        hv->table = tbl;
        return hv;
    }
}

static void *metal_func_handle_get(void *vctx, const KernelGpuContext *gctx, uint32_t pso_handle, uint32_t pso_kind, uint32_t fn_handle) {
    (void)vctx;
    if (!gctx || !pso_handle || !fn_handle) return NULL;
    HostMetalFunction *hf = kernel_gpu_lookup(gctx, fn_handle, VMIA_GPU_OBJ_FUNCTION);
    if (!hf || !hf->function) return NULL;
    @autoreleasepool {
        id<MTLFunctionHandle> fh = nil;
        @try {
            if (pso_kind == VMIA_GPU_OBJ_COMPUTE_PIPELINE) {
                HostMetalComputePipeline *hp = kernel_gpu_lookup(gctx, pso_handle, VMIA_GPU_OBJ_COMPUTE_PIPELINE);
                if (hp && hp->state) fh = [hp->state functionHandleWithFunction:hf->function];
            } else if (pso_kind == VMIA_GPU_OBJ_RENDER_PIPELINE) {
                HostMetalRenderPipeline *hp = kernel_gpu_lookup(gctx, pso_handle, VMIA_GPU_OBJ_RENDER_PIPELINE);
                if (hp && hp->state) fh = [hp->state functionHandleWithFunction:hf->function stage:MTLRenderStageFragment];
            }
        } @catch (NSException *ex) { (void)ex; fh = nil; }
        if (!fh) return NULL;
        HostMetalFuncHandle *hfh = calloc(1, sizeof(*hfh));
        if (!hfh) return NULL;
        hfh->handle = fh;
        return hfh;
    }
}

static int metal_vft_set_func(void *vctx, const KernelGpuContext *gctx, uint32_t vft_handle, uint32_t fh_handle, uint32_t index) {
    (void)vctx;
    if (!gctx || !vft_handle) return -1;
    HostMetalVft *hv = kernel_gpu_lookup(gctx, vft_handle, VMIA_GPU_OBJ_VISIBLE_FUNC_TABLE);
    if (!hv || !hv->table) return -1;
    id<MTLFunctionHandle> fh = nil;
    if (fh_handle) {
        HostMetalFuncHandle *hfh = kernel_gpu_lookup(gctx, fh_handle, VMIA_GPU_OBJ_FUNC_HANDLE);
        if (hfh) fh = hfh->handle;
    }
    @autoreleasepool {
        @try {
            [hv->table setFunction:fh atIndex:index];
            return 0;
        } @catch (NSException *ex) { (void)ex; return -1; }
    }
}

static void *metal_icb_create(void *vctx, const VmiaGpuIcbDesc *desc) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx || !ctx->device || !desc || !desc->max_command_count) return NULL;
    @autoreleasepool {
        MTLIndirectCommandBufferDescriptor *d = [MTLIndirectCommandBufferDescriptor new];
        d.commandTypes = (MTLIndirectCommandType)desc->command_types;
        d.inheritBuffers = desc->inherit_buffers != 0;
        d.inheritPipelineState = desc->inherit_pipeline_state != 0;
        d.maxVertexBufferBindCount = desc->max_vertex_buffer_bind_count;
        d.maxFragmentBufferBindCount = desc->max_fragment_buffer_bind_count;
        d.maxKernelBufferBindCount = desc->max_kernel_buffer_bind_count;
        id<MTLIndirectCommandBuffer> icb = nil;
        @try {
            icb = [ctx->device newIndirectCommandBufferWithDescriptor:d
                                                      maxCommandCount:desc->max_command_count
                                                              options:MTLResourceStorageModeShared];
        } @catch (NSException *ex) { (void)ex; icb = nil; }
        if (!icb) return NULL;
        HostMetalIcb *hi = calloc(1, sizeof(*hi));
        if (!hi) return NULL;
        hi->icb = icb;
        return hi;
    }
}

static void metal_object_destroy(void *vctx, uint32_t kind, void *backend_obj) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!backend_obj) return;
    @autoreleasepool {
        // Only drain in-flight GPU work when destroying a resource whose host mmap
        // backing is about to be unmapped by gpu_server; Metal retains all other
        // objects referenced by in-flight command buffers until GPU completion.
        int needs_drain = 0;
        if (kind == VMIA_GPU_OBJ_BUFFER) {
            HostMetalBuffer *hb = (HostMetalBuffer *)backend_obj;
            needs_drain = hb->zero_copy;
        } else if (kind == VMIA_GPU_OBJ_TEXTURE) {
            HostMetalTexture *ht = (HostMetalTexture *)backend_obj;
            needs_drain = (ht->backing_buffer != nil || ht->zero_copy_surface);
        }
        if (needs_drain && ctx) metal_wait_last_cmd(ctx);
        switch (kind) {
        case VMIA_GPU_OBJ_BUFFER: {
            HostMetalBuffer *hb = (HostMetalBuffer *)backend_obj;
            hb->buffer = nil;
            free(hb);
            break;
        }
        case VMIA_GPU_OBJ_TEXTURE: {
            HostMetalTexture *ht = (HostMetalTexture *)backend_obj;
            if (ht->backing_buffer && ctx && ctx->fallback_surface_count) --ctx->fallback_surface_count;
            ht->texture = nil;
            ht->backing_buffer = nil;
            if (ht->iosurface) {
                CFRelease(ht->iosurface);
                ht->iosurface = NULL;
            }
            free(ht);
            break;
        }
        case VMIA_GPU_OBJ_LIBRARY: {
            HostMetalLibrary *hl = (HostMetalLibrary *)backend_obj;
            hl->library = nil;
            free(hl);
            break;
        }
        case VMIA_GPU_OBJ_RENDER_PIPELINE: {
            HostMetalRenderPipeline *hp = (HostMetalRenderPipeline *)backend_obj;
            hp->state = nil;
            free(hp);
            break;
        }
        case VMIA_GPU_OBJ_COMPUTE_PIPELINE: {
            HostMetalComputePipeline *hp = (HostMetalComputePipeline *)backend_obj;
            hp->state = nil;
            free(hp);
            break;
        }
        case VMIA_GPU_OBJ_SAMPLER: {
            HostMetalSampler *hs = (HostMetalSampler *)backend_obj;
            hs->state = nil;
            free(hs);
            break;
        }
        case VMIA_GPU_OBJ_DEPTH_STENCIL: {
            HostMetalDepthStencil *hds = (HostMetalDepthStencil *)backend_obj;
            hds->state = nil;
            free(hds);
            break;
        }
        case VMIA_GPU_OBJ_FUNCTION: {
            HostMetalFunction *hf = (HostMetalFunction *)backend_obj;
            hf->function = nil;
            free(hf);
            break;
        }
        case VMIA_GPU_OBJ_FENCE: {
            HostMetalFence *hf = (HostMetalFence *)backend_obj;
            hf->fence = nil;
            free(hf);
            break;
        }
        case VMIA_GPU_OBJ_EVENT: {
            HostMetalEvent *he = (HostMetalEvent *)backend_obj;
            he->event = nil;
            free(he);
            break;
        }
        case VMIA_GPU_OBJ_VISIBLE_FUNC_TABLE: {
            HostMetalVft *hv = (HostMetalVft *)backend_obj;
            hv->table = nil;
            free(hv);
            break;
        }
        case VMIA_GPU_OBJ_FUNC_HANDLE: {
            HostMetalFuncHandle *hfh = (HostMetalFuncHandle *)backend_obj;
            hfh->handle = nil;
            free(hfh);
            break;
        }
        case VMIA_GPU_OBJ_ICB: {
            HostMetalIcb *hi = (HostMetalIcb *)backend_obj;
            hi->icb = nil;
            free(hi);
            break;
        }
        default:
            break;
        }
    }
}

typedef struct {
    HostMetalTexture *items[128];
    uint32_t count;
} MetalSurfaceList;

static void metal_surface_list_add(MetalSurfaceList *list, HostMetalTexture *texture) {
    if (!texture || !texture->texture || !texture->bytes_per_row) return;
    if (!texture->backing_buffer && !texture->zero_copy_surface && !(texture->iosurface && texture->guest_pixels_va)) return;
    for (uint32_t i = 0; i < list->count; ++i)
        if (list->items[i] == texture) return;
    if (list->count < sizeof(list->items) / sizeof(list->items[0]))
        list->items[list->count++] = texture;
}

// The final blit writes the entire base image back to the shared pages.
// Import the destination first when the copy leaves any of those pixels intact.
static void metal_preserve_blit_target(MetalSurfaceList *reads, HostMetalTexture *dst,
                                       uint32_t level, uint32_t slice, uint32_t x, uint32_t y,
                                       uint32_t width, uint32_t height) {
    if (dst && (level || slice || x || y || width != dst->width || height != dst->height))
        metal_surface_list_add(reads, dst);
}

static int metal_submit(void *vctx, const KernelGpuContext *gctx,
                        const void *cmd_bytes, size_t cmd_len, uint64_t *fence_out) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx || !ctx->queue || !gctx) return -1;
    @autoreleasepool {
        id<MTLCommandBuffer> cb = [ctx->queue commandBuffer];
        if (!cb) return -1;

        id<MTLRenderCommandEncoder> renc = nil;
        id<MTLComputeCommandEncoder> cenc = nil;
        id<MTLBlitCommandEncoder> benc = nil;
        @try {
        // Import shared pixels once before encoding any reads or partial writes.
        // Skip the full pre-pass when all IOSurface textures are zero-copy linear views.
        if (ctx->fallback_surface_count > 0) {
            MetalSurfaceList reads = {0};
            const uint8_t *sp = (const uint8_t *)cmd_bytes;
            size_t soff = 0;
            while (sp && soff + sizeof(VmiaGpuCmdHeader) <= cmd_len) {
                VmiaGpuCmdHeader sh;
                memcpy(&sh, sp + soff, sizeof(sh));
                if (sh.size < sizeof(sh) || soff + sh.size > cmd_len) break;
                if ((sh.op == VMIA_GPU_CMD_SET_FRAGMENT_TEXTURE || sh.op == VMIA_GPU_CMD_SET_VERTEX_TEXTURE ||
                     sh.op == VMIA_GPU_CMD_SET_COMPUTE_TEXTURE || sh.op == VMIA_GPU_CMD_SET_TILE_TEXTURE) &&
                    sh.size >= sizeof(VmiaGpuCmdBindSlot)) {
                    VmiaGpuCmdBindSlot bs;
                    memcpy(&bs, sp + soff, sizeof(bs));
                    HostMetalTexture *ht = kernel_gpu_lookup(gctx, bs.handle, VMIA_GPU_OBJ_TEXTURE);
                    metal_surface_list_add(&reads, ht);
                } else if (sh.op == VMIA_GPU_CMD_USE_RESOURCE && sh.size >= sizeof(VmiaGpuCmdUseResource)) {
                    VmiaGpuCmdUseResource ur;
                    memcpy(&ur, sp + soff, sizeof(ur));
                    if (ur.resource_kind == VMIA_GPU_OBJ_TEXTURE && (ur.usage & MTLResourceUsageRead)) {
                        HostMetalTexture *ht = kernel_gpu_lookup(gctx, ur.resource, VMIA_GPU_OBJ_TEXTURE);
                        metal_surface_list_add(&reads, ht);
                    }
                } else if (sh.op == VMIA_GPU_CMD_BEGIN_RENDER_PASS && sh.size >= sizeof(VmiaGpuCmdBeginRenderPass)) {
                    VmiaGpuCmdBeginRenderPass rp;
                    memcpy(&rp, sp + soff, sizeof(rp));
                    uint32_t cc = rp.color_count > VMIA_GPU_MAX_COLOR_ATTACHMENTS ? VMIA_GPU_MAX_COLOR_ATTACHMENTS : rp.color_count;
                    for (uint32_t i = 0; i < cc; ++i) {
                        if (rp.colors[i].load_action != MTLLoadActionLoad) continue;
                        HostMetalTexture *ht = kernel_gpu_lookup(gctx, rp.colors[i].texture, VMIA_GPU_OBJ_TEXTURE);
                        metal_surface_list_add(&reads, ht);
                    }
                } else if (sh.op == VMIA_GPU_CMD_BLIT_COPY_TEX_TO_TEX && sh.size >= sizeof(VmiaGpuCmdBlitCopyTex)) {
                    VmiaGpuCmdBlitCopyTex bt;
                    memcpy(&bt, sp + soff, sizeof(bt));
                    HostMetalTexture *ht = kernel_gpu_lookup(gctx, bt.src_texture, VMIA_GPU_OBJ_TEXTURE);
                    metal_surface_list_add(&reads, ht);
                    HostMetalTexture *dst = kernel_gpu_lookup(gctx, bt.dst_texture, VMIA_GPU_OBJ_TEXTURE);
                    if (bt.slice_count && bt.level_count) {
                        if (bt.dst_level || bt.dst_slice) metal_surface_list_add(&reads, dst);
                    } else {
                        metal_preserve_blit_target(&reads, dst, bt.dst_level, bt.dst_slice,
                                                   bt.dst_x, bt.dst_y, bt.width, bt.height);
                    }
                } else if ((sh.op == VMIA_GPU_CMD_BLIT_COPY_TEX_TO_BUF ||
                            sh.op == VMIA_GPU_CMD_BLIT_COPY_BUF_TO_TEX) && sh.size >= sizeof(VmiaGpuCmdBlitBufTex)) {
                    VmiaGpuCmdBlitBufTex bt;
                    memcpy(&bt, sp + soff, sizeof(bt));
                    HostMetalTexture *ht = kernel_gpu_lookup(gctx, bt.texture, VMIA_GPU_OBJ_TEXTURE);
                    if (sh.op == VMIA_GPU_CMD_BLIT_COPY_TEX_TO_BUF)
                        metal_surface_list_add(&reads, ht);
                    else
                        metal_preserve_blit_target(&reads, ht, bt.level, bt.slice, bt.x, bt.y, bt.width, bt.height);
                } else if (sh.op == VMIA_GPU_CMD_BLIT_GENERATE_MIPMAPS && sh.size >= sizeof(VmiaGpuCmdHandle)) {
                    VmiaGpuCmdHandle ch;
                    memcpy(&ch, sp + soff, sizeof(ch));
                    HostMetalTexture *ht = kernel_gpu_lookup(gctx, ch.handle, VMIA_GPU_OBJ_TEXTURE);
                    metal_surface_list_add(&reads, ht);
                }
                soff += sh.size;
            }
            if (reads.count > 0) {
                id<MTLBlitCommandEncoder> blitIn = nil;
                for (uint32_t k = 0; k < reads.count; ++k) {
                    HostMetalTexture *ht = reads.items[k];
                    if (ht && ht->iosurface && ht->guest_pixels_va) {
                        sync_iosurface_from_guest(ht);
                        continue;
                    }
                    if (!ht || !ht->backing_buffer) continue;
                    if (!blitIn) blitIn = [cb blitCommandEncoder];
                    [blitIn copyFromBuffer:ht->backing_buffer
                              sourceOffset:0
                         sourceBytesPerRow:ht->bytes_per_row
                       sourceBytesPerImage:ht->pixels_size
                                sourceSize:MTLSizeMake(ht->width, ht->height, 1)
                                 toTexture:ht->texture
                          destinationSlice:0
                          destinationLevel:0
                         destinationOrigin:MTLOriginMake(0, 0, 0)];
                }
                if (blitIn) [blitIn endEncoding];
            }
        }

        MetalSurfaceList written = {0};

        const uint8_t *p = (const uint8_t *)cmd_bytes;
        size_t off = 0;
        while (p && off + sizeof(VmiaGpuCmdHeader) <= cmd_len) {
            VmiaGpuCmdHeader hdr;
            memcpy(&hdr, p + off, sizeof(hdr));
            if (hdr.size < sizeof(hdr) || off + hdr.size > cmd_len) break;
            const uint8_t *cmd = p + off;
            off += hdr.size;

            switch (hdr.op) {
            case VMIA_GPU_CMD_BEGIN_RENDER_PASS: {
                if (renc) { [renc endEncoding]; renc = nil; }
                if (cenc) { [cenc endEncoding]; cenc = nil; }
                if (benc) { [benc endEncoding]; benc = nil; }
                if (hdr.size < sizeof(VmiaGpuCmdBeginRenderPass)) break;
                VmiaGpuCmdBeginRenderPass rp;
                memcpy(&rp, cmd, sizeof(rp));
                MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                uint32_t cc = rp.color_count;
                if (cc > VMIA_GPU_MAX_COLOR_ATTACHMENTS) cc = VMIA_GPU_MAX_COLOR_ATTACHMENTS;
                for (uint32_t i = 0; i < cc; ++i) {
                    HostMetalTexture *ht = kernel_gpu_lookup(gctx, rp.colors[i].texture, VMIA_GPU_OBJ_TEXTURE);
                    if (!ht || !ht->texture) continue;
                    MTLRenderPassColorAttachmentDescriptor *ca = rpd.colorAttachments[i];
                    ca.texture = ht->texture;
                    ca.level = rp.colors[i].level;
                    ca.slice = rp.colors[i].slice;
                    ca.depthPlane = rp.colors[i].depth_plane;
                    ca.loadAction = (MTLLoadAction)rp.colors[i].load_action;
                    ca.storeAction = (MTLStoreAction)rp.colors[i].store_action;
                    ca.clearColor = MTLClearColorMake(rp.colors[i].clear_r, rp.colors[i].clear_g,
                                                      rp.colors[i].clear_b, rp.colors[i].clear_a);
                    if (rp.colors[i].resolve_texture) {
                        HostMetalTexture *rt = kernel_gpu_lookup(gctx, rp.colors[i].resolve_texture, VMIA_GPU_OBJ_TEXTURE);
                        if (rt && rt->texture) {
                            ca.resolveTexture = rt->texture;
                            ca.resolveLevel = rp.colors[i].resolve_level;
                            ca.resolveSlice = rp.colors[i].resolve_slice;
                            ca.resolveDepthPlane = rp.colors[i].resolve_depth_plane;
                            metal_surface_list_add(&written, rt);
                        }
                    }
                    metal_surface_list_add(&written, ht);
                }
                if (rp.depth_texture) {
                    HostMetalTexture *dt = kernel_gpu_lookup(gctx, rp.depth_texture, VMIA_GPU_OBJ_TEXTURE);
                    if (dt && dt->texture) {
                        rpd.depthAttachment.texture = dt->texture;
                        rpd.depthAttachment.level = rp.depth_level;
                        rpd.depthAttachment.slice = rp.depth_slice;
                        rpd.depthAttachment.loadAction = (MTLLoadAction)rp.depth_load_action;
                        rpd.depthAttachment.storeAction = (MTLStoreAction)rp.depth_store_action;
                        rpd.depthAttachment.clearDepth = rp.clear_depth;
                        if (rp.depth_resolve_texture) {
                            HostMetalTexture *drt = kernel_gpu_lookup(gctx, rp.depth_resolve_texture, VMIA_GPU_OBJ_TEXTURE);
                            if (drt && drt->texture) {
                                rpd.depthAttachment.resolveTexture = drt->texture;
                                rpd.depthAttachment.depthResolveFilter = (MTLMultisampleDepthResolveFilter)rp.depth_resolve_filter;
                            }
                        }
                    }
                }
                if (rp.stencil_texture) {
                    HostMetalTexture *st = kernel_gpu_lookup(gctx, rp.stencil_texture, VMIA_GPU_OBJ_TEXTURE);
                    if (st && st->texture) {
                        rpd.stencilAttachment.texture = st->texture;
                        rpd.stencilAttachment.level = rp.stencil_level;
                        rpd.stencilAttachment.slice = rp.stencil_slice;
                        rpd.stencilAttachment.loadAction = (MTLLoadAction)rp.stencil_load_action;
                        rpd.stencilAttachment.storeAction = (MTLStoreAction)rp.stencil_store_action;
                        rpd.stencilAttachment.clearStencil = rp.clear_stencil;
                        if (rp.stencil_resolve_texture) {
                            HostMetalTexture *srt = kernel_gpu_lookup(gctx, rp.stencil_resolve_texture, VMIA_GPU_OBJ_TEXTURE);
                            if (srt && srt->texture) {
                                rpd.stencilAttachment.resolveTexture = srt->texture;
                                rpd.stencilAttachment.stencilResolveFilter = (MTLMultisampleStencilResolveFilter)rp.stencil_resolve_filter;
                            }
                        }
                    }
                }
                if (rp.visibility_result_buffer) {
                    HostMetalBuffer *vb = kernel_gpu_lookup(gctx, rp.visibility_result_buffer, VMIA_GPU_OBJ_BUFFER);
                    if (vb && vb->buffer) rpd.visibilityResultBuffer = vb->buffer;
                }
                if (rp.render_target_width) rpd.renderTargetWidth = rp.render_target_width;
                if (rp.render_target_height) rpd.renderTargetHeight = rp.render_target_height;
                if (rp.render_target_array_length) rpd.renderTargetArrayLength = rp.render_target_array_length;
                if (rp.default_raster_sample_count) rpd.defaultRasterSampleCount = rp.default_raster_sample_count;
                if (rp.tile_width) rpd.tileWidth = rp.tile_width;
                if (rp.tile_height) rpd.tileHeight = rp.tile_height;
                if (rp.imageblock_sample_length) rpd.imageblockSampleLength = rp.imageblock_sample_length;
                if (rp.threadgroup_memory_length) rpd.threadgroupMemoryLength = rp.threadgroup_memory_length;
                if (rp.sample_position_count > 0 && rp.sample_position_count <= 8) {
                    MTLSamplePosition sp[8];
                    for (uint32_t si = 0; si < rp.sample_position_count; ++si)
                        sp[si] = MTLSamplePositionMake(rp.sample_positions[si][0], rp.sample_positions[si][1]);
                    [rpd setSamplePositions:sp count:rp.sample_position_count];
                }
                renc = [cb renderCommandEncoderWithDescriptor:rpd];
                break;
            }
            case VMIA_GPU_CMD_END_RENDER_PASS:
                if (renc) { [renc endEncoding]; renc = nil; }
                break;
            case VMIA_GPU_CMD_SET_RENDER_PIPELINE: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdHandle)) break;
                VmiaGpuCmdHandle ch;
                memcpy(&ch, cmd, sizeof(ch));
                HostMetalRenderPipeline *hp = kernel_gpu_lookup(gctx, ch.handle, VMIA_GPU_OBJ_RENDER_PIPELINE);
                if (hp && hp->state) [renc setRenderPipelineState:hp->state];
                break;
            }
            case VMIA_GPU_CMD_SET_DEPTH_STENCIL: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdHandle)) break;
                VmiaGpuCmdHandle ch;
                memcpy(&ch, cmd, sizeof(ch));
                HostMetalDepthStencil *hds = kernel_gpu_lookup(gctx, ch.handle, VMIA_GPU_OBJ_DEPTH_STENCIL);
                if (hds && hds->state) [renc setDepthStencilState:hds->state];
                break;
            }
            case VMIA_GPU_CMD_SET_VIEWPORT: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdViewport)) break;
                VmiaGpuCmdViewport vp;
                memcpy(&vp, cmd, sizeof(vp));
                [renc setViewport:(MTLViewport){vp.origin_x, vp.origin_y, vp.width, vp.height, vp.znear, vp.zfar}];
                break;
            }
            case VMIA_GPU_CMD_SET_SCISSOR: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdScissor)) break;
                VmiaGpuCmdScissor sc;
                memcpy(&sc, cmd, sizeof(sc));
                [renc setScissorRect:(MTLScissorRect){sc.x, sc.y, sc.width, sc.height}];
                break;
            }
            case VMIA_GPU_CMD_SET_CULL_MODE: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdU32)) break;
                VmiaGpuCmdU32 cu;
                memcpy(&cu, cmd, sizeof(cu));
                [renc setCullMode:(MTLCullMode)cu.value];
                break;
            }
            case VMIA_GPU_CMD_SET_FRONT_FACING: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdU32)) break;
                VmiaGpuCmdU32 cu;
                memcpy(&cu, cmd, sizeof(cu));
                [renc setFrontFacingWinding:(MTLWinding)cu.value];
                break;
            }
            case VMIA_GPU_CMD_SET_TRIANGLE_FILL_MODE: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdU32)) break;
                VmiaGpuCmdU32 cu;
                memcpy(&cu, cmd, sizeof(cu));
                [renc setTriangleFillMode:(MTLTriangleFillMode)cu.value];
                break;
            }
            case VMIA_GPU_CMD_SET_DEPTH_CLIP_MODE: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdU32)) break;
                VmiaGpuCmdU32 cu;
                memcpy(&cu, cmd, sizeof(cu));
                [renc setDepthClipMode:(MTLDepthClipMode)cu.value];
                break;
            }
            case VMIA_GPU_CMD_SET_DEPTH_BIAS: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdDepthBias)) break;
                VmiaGpuCmdDepthBias db;
                memcpy(&db, cmd, sizeof(db));
                [renc setDepthBias:db.bias slopeScale:db.slope_scale clamp:db.clamp];
                break;
            }
            case VMIA_GPU_CMD_SET_COLOR_STORE_ACTION: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdU32Pair)) break;
                VmiaGpuCmdU32Pair pr;
                memcpy(&pr, cmd, sizeof(pr));
                [renc setColorStoreAction:(MTLStoreAction)pr.a atIndex:pr.b];
                break;
            }
            case VMIA_GPU_CMD_SET_DEPTH_STORE_ACTION: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdU32)) break;
                VmiaGpuCmdU32 cu;
                memcpy(&cu, cmd, sizeof(cu));
                [renc setDepthStoreAction:(MTLStoreAction)cu.value];
                break;
            }
            case VMIA_GPU_CMD_SET_STENCIL_STORE_ACTION: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdU32)) break;
                VmiaGpuCmdU32 cu;
                memcpy(&cu, cmd, sizeof(cu));
                [renc setStencilStoreAction:(MTLStoreAction)cu.value];
                break;
            }
            case VMIA_GPU_CMD_SET_COLOR_STORE_ACTION_OPTS: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdU32Pair)) break;
                VmiaGpuCmdU32Pair pr;
                memcpy(&pr, cmd, sizeof(pr));
                [renc setColorStoreActionOptions:(MTLStoreActionOptions)pr.a atIndex:pr.b];
                break;
            }
            case VMIA_GPU_CMD_SET_DEPTH_STORE_ACTION_OPTS: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdU32)) break;
                VmiaGpuCmdU32 cu;
                memcpy(&cu, cmd, sizeof(cu));
                [renc setDepthStoreActionOptions:(MTLStoreActionOptions)cu.value];
                break;
            }
            case VMIA_GPU_CMD_SET_STENCIL_STORE_ACTION_OPTS: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdU32)) break;
                VmiaGpuCmdU32 cu;
                memcpy(&cu, cmd, sizeof(cu));
                [renc setStencilStoreActionOptions:(MTLStoreActionOptions)cu.value];
                break;
            }
            case VMIA_GPU_CMD_SET_VISIBILITY_RESULT_MODE: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdVisibilityMode)) break;
                VmiaGpuCmdVisibilityMode vm;
                memcpy(&vm, cmd, sizeof(vm));
                [renc setVisibilityResultMode:(MTLVisibilityResultMode)vm.mode offset:(NSUInteger)vm.offset];
                break;
            }
            case VMIA_GPU_CMD_SET_VIEWPORTS: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdViewports)) break;
                VmiaGpuCmdViewports vp;
                memcpy(&vp, cmd, sizeof(vp));
                uint32_t cnt = vp.count;
                if (cnt > 0 && cnt <= 16 && sizeof(vp) + (size_t)cnt * sizeof(VmiaGpuViewportItem) <= hdr.size) {
                    MTLViewport arr[16];
                    const VmiaGpuViewportItem *items = (const VmiaGpuViewportItem *)(cmd + sizeof(vp));
                    for (uint32_t i = 0; i < cnt; ++i) {
                        VmiaGpuViewportItem it;
                        memcpy(&it, &items[i], sizeof(it));
                        arr[i] = (MTLViewport){it.origin_x, it.origin_y, it.width, it.height, it.znear, it.zfar};
                    }
                    [renc setViewports:arr count:cnt];
                }
                break;
            }
            case VMIA_GPU_CMD_SET_SCISSOR_RECTS: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdScissorRects)) break;
                VmiaGpuCmdScissorRects sr;
                memcpy(&sr, cmd, sizeof(sr));
                uint32_t cnt = sr.count;
                if (cnt > 0 && cnt <= 16 && sizeof(sr) + (size_t)cnt * sizeof(VmiaGpuScissorItem) <= hdr.size) {
                    MTLScissorRect arr[16];
                    const VmiaGpuScissorItem *items = (const VmiaGpuScissorItem *)(cmd + sizeof(sr));
                    for (uint32_t i = 0; i < cnt; ++i) {
                        VmiaGpuScissorItem it;
                        memcpy(&it, &items[i], sizeof(it));
                        arr[i] = (MTLScissorRect){it.x, it.y, it.width, it.height};
                    }
                    [renc setScissorRects:arr count:cnt];
                }
                break;
            }
            case VMIA_GPU_CMD_SET_VERTEX_BUFFER:
            case VMIA_GPU_CMD_SET_FRAGMENT_BUFFER:
            case VMIA_GPU_CMD_SET_COMPUTE_BUFFER: {
                if (hdr.size < sizeof(VmiaGpuCmdBindBuffer)) break;
                VmiaGpuCmdBindBuffer bb;
                memcpy(&bb, cmd, sizeof(bb));
                id<MTLBuffer> mbuf = nil;
                if (bb.handle) {
                    HostMetalBuffer *hb = kernel_gpu_lookup(gctx, bb.handle, VMIA_GPU_OBJ_BUFFER);
                    if (!hb || !hb->buffer) break;
                    mbuf = hb->buffer;
                }
                int has_stride = (bb.attribute_stride != UINT64_MAX);
                if (hdr.op == VMIA_GPU_CMD_SET_VERTEX_BUFFER && renc) {
                    if (has_stride) [renc setVertexBuffer:mbuf offset:(NSUInteger)bb.offset attributeStride:(NSUInteger)bb.attribute_stride atIndex:bb.index];
                    else [renc setVertexBuffer:mbuf offset:(NSUInteger)bb.offset atIndex:bb.index];
                } else if (hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_BUFFER && renc) {
                    [renc setFragmentBuffer:mbuf offset:(NSUInteger)bb.offset atIndex:bb.index];
                } else if (hdr.op == VMIA_GPU_CMD_SET_COMPUTE_BUFFER && cenc) {
                    if (has_stride) [cenc setBuffer:mbuf offset:(NSUInteger)bb.offset attributeStride:(NSUInteger)bb.attribute_stride atIndex:bb.index];
                    else [cenc setBuffer:mbuf offset:(NSUInteger)bb.offset atIndex:bb.index];
                }
                break;
            }
            case VMIA_GPU_CMD_SET_VERTEX_BYTES:
            case VMIA_GPU_CMD_SET_FRAGMENT_BYTES:
            case VMIA_GPU_CMD_SET_COMPUTE_BYTES: {
                if (hdr.size < sizeof(VmiaGpuCmdBindBytes)) break;
                VmiaGpuCmdBindBytes bb;
                memcpy(&bb, cmd, sizeof(bb));
                if (sizeof(bb) + bb.byte_length > hdr.size) break;
                const void *bytes = cmd + sizeof(bb);
                int has_stride = (bb.attribute_stride != UINT64_MAX);
                if (hdr.op == VMIA_GPU_CMD_SET_VERTEX_BYTES && renc) {
                    if (has_stride) [renc setVertexBytes:bytes length:bb.byte_length attributeStride:(NSUInteger)bb.attribute_stride atIndex:bb.index];
                    else [renc setVertexBytes:bytes length:bb.byte_length atIndex:bb.index];
                } else if (hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_BYTES && renc) {
                    [renc setFragmentBytes:bytes length:bb.byte_length atIndex:bb.index];
                } else if (hdr.op == VMIA_GPU_CMD_SET_COMPUTE_BYTES && cenc) {
                    if (has_stride) [cenc setBytes:bytes length:bb.byte_length attributeStride:(NSUInteger)bb.attribute_stride atIndex:bb.index];
                    else [cenc setBytes:bytes length:bb.byte_length atIndex:bb.index];
                }
                break;
            }
            case VMIA_GPU_CMD_SET_FRAGMENT_TEXTURE:
            case VMIA_GPU_CMD_SET_VERTEX_TEXTURE:
            case VMIA_GPU_CMD_SET_COMPUTE_TEXTURE: {
                if (hdr.size < sizeof(VmiaGpuCmdBindSlot)) break;
                VmiaGpuCmdBindSlot bs;
                memcpy(&bs, cmd, sizeof(bs));
                HostMetalTexture *ht = NULL;
                id<MTLTexture> mtex = nil;
                if (bs.handle) {
                    ht = kernel_gpu_lookup(gctx, bs.handle, VMIA_GPU_OBJ_TEXTURE);
                    if (!ht || !ht->texture) break;
                    mtex = ht->texture;
                }
                if (hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_TEXTURE && renc)
                    [renc setFragmentTexture:mtex atIndex:bs.index];
                else if (hdr.op == VMIA_GPU_CMD_SET_VERTEX_TEXTURE && renc)
                    [renc setVertexTexture:mtex atIndex:bs.index];
                else if (hdr.op == VMIA_GPU_CMD_SET_COMPUTE_TEXTURE && cenc) {
                    [cenc setTexture:mtex atIndex:bs.index];
                    metal_surface_list_add(&written, ht);
                }
                break;
            }
            case VMIA_GPU_CMD_SET_FRAGMENT_SAMPLER:
            case VMIA_GPU_CMD_SET_VERTEX_SAMPLER:
            case VMIA_GPU_CMD_SET_COMPUTE_SAMPLER: {
                if (hdr.size < sizeof(VmiaGpuCmdBindSlot)) break;
                VmiaGpuCmdBindSlot bs;
                memcpy(&bs, cmd, sizeof(bs));
                id<MTLSamplerState> msamp = nil;
                if (bs.handle) {
                    HostMetalSampler *hs = kernel_gpu_lookup(gctx, bs.handle, VMIA_GPU_OBJ_SAMPLER);
                    if (!hs || !hs->state) break;
                    msamp = hs->state;
                }
                int has_lod = 0;
                float lod_min = 0.0f, lod_max = 1000.0f;
                if (hdr.size >= sizeof(VmiaGpuCmdSamplerLod)) {
                    VmiaGpuCmdSamplerLod sl;
                    memcpy(&sl, cmd, sizeof(sl));
                    if (sl.has_lod) { has_lod = 1; lod_min = sl.lod_min; lod_max = sl.lod_max; }
                }
                if (hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_SAMPLER && renc) {
                    if (has_lod && msamp) [renc setFragmentSamplerState:msamp lodMinClamp:lod_min lodMaxClamp:lod_max atIndex:bs.index];
                    else [renc setFragmentSamplerState:msamp atIndex:bs.index];
                } else if (hdr.op == VMIA_GPU_CMD_SET_VERTEX_SAMPLER && renc) {
                    if (has_lod && msamp) [renc setVertexSamplerState:msamp lodMinClamp:lod_min lodMaxClamp:lod_max atIndex:bs.index];
                    else [renc setVertexSamplerState:msamp atIndex:bs.index];
                } else if (hdr.op == VMIA_GPU_CMD_SET_COMPUTE_SAMPLER && cenc) {
                    if (has_lod && msamp) [cenc setSamplerState:msamp lodMinClamp:lod_min lodMaxClamp:lod_max atIndex:bs.index];
                    else [cenc setSamplerState:msamp atIndex:bs.index];
                }
                break;
            }
            case VMIA_GPU_CMD_SET_VERTEX_BUFFER_OFFSET:
            case VMIA_GPU_CMD_SET_FRAGMENT_BUFFER_OFFSET:
            case VMIA_GPU_CMD_SET_COMPUTE_BUFFER_OFFSET: {
                if (hdr.size < sizeof(VmiaGpuCmdBindBuffer)) break;
                VmiaGpuCmdBindBuffer bb;
                memcpy(&bb, cmd, sizeof(bb));
                int has_stride = (bb.attribute_stride != UINT64_MAX);
                if (hdr.op == VMIA_GPU_CMD_SET_VERTEX_BUFFER_OFFSET && renc) {
                    if (has_stride) [renc setVertexBufferOffset:(NSUInteger)bb.offset attributeStride:(NSUInteger)bb.attribute_stride atIndex:bb.index];
                    else [renc setVertexBufferOffset:(NSUInteger)bb.offset atIndex:bb.index];
                } else if (hdr.op == VMIA_GPU_CMD_SET_FRAGMENT_BUFFER_OFFSET && renc) {
                    [renc setFragmentBufferOffset:(NSUInteger)bb.offset atIndex:bb.index];
                } else if (hdr.op == VMIA_GPU_CMD_SET_COMPUTE_BUFFER_OFFSET && cenc) {
                    if (has_stride) [cenc setBufferOffset:(NSUInteger)bb.offset attributeStride:(NSUInteger)bb.attribute_stride atIndex:bb.index];
                    else [cenc setBufferOffset:(NSUInteger)bb.offset atIndex:bb.index];
                }
                break;
            }
            case VMIA_GPU_CMD_SET_BLEND_COLOR: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdBlendColor)) break;
                VmiaGpuCmdBlendColor bc;
                memcpy(&bc, cmd, sizeof(bc));
                [renc setBlendColorRed:bc.r green:bc.g blue:bc.b alpha:bc.a];
                break;
            }
            case VMIA_GPU_CMD_SET_STENCIL_REF: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdU32)) break;
                VmiaGpuCmdU32 sr;
                memcpy(&sr, cmd, sizeof(sr));
                if (sr.reserved & 0x80000000u)
                    [renc setStencilFrontReferenceValue:sr.value backReferenceValue:(sr.reserved & 0x7fffffffu)];
                else
                    [renc setStencilReferenceValue:sr.value];
                break;
            }
            case VMIA_GPU_CMD_MEMORY_BARRIER: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdBarrier)) break;
                VmiaGpuCmdBarrier mb;
                memcpy(&mb, cmd, sizeof(mb));
                if (mb.scope)
                    [renc memoryBarrierWithScope:(MTLBarrierScope)mb.scope
                                     afterStages:(MTLRenderStages)mb.after_stages
                                    beforeStages:(MTLRenderStages)mb.before_stages];
                else
                    [renc memoryBarrierWithScope:MTLBarrierScopeRenderTargets
                                     afterStages:MTLRenderStageFragment
                                    beforeStages:MTLRenderStageFragment];
                break;
            }
            case VMIA_GPU_CMD_DRAW_PRIMITIVES: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdDrawPrimitives)) break;
                VmiaGpuCmdDrawPrimitives dp;
                memcpy(&dp, cmd, sizeof(dp));
                [renc drawPrimitives:(MTLPrimitiveType)dp.primitive_type
                         vertexStart:dp.vertex_start
                         vertexCount:dp.vertex_count
                       instanceCount:dp.instance_count ? dp.instance_count : 1
                        baseInstance:dp.base_instance];
                break;
            }
            case VMIA_GPU_CMD_DRAW_INDEXED: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdDrawIndexed)) break;
                VmiaGpuCmdDrawIndexed di;
                memcpy(&di, cmd, sizeof(di));
                HostMetalBuffer *ib = kernel_gpu_lookup(gctx, di.index_buffer, VMIA_GPU_OBJ_BUFFER);
                if (!ib || !ib->buffer) break;
                [renc drawIndexedPrimitives:(MTLPrimitiveType)di.primitive_type
                                 indexCount:di.index_count
                                  indexType:(MTLIndexType)di.index_type
                                indexBuffer:ib->buffer
                          indexBufferOffset:(NSUInteger)di.index_buffer_offset
                              instanceCount:di.instance_count ? di.instance_count : 1
                                 baseVertex:di.base_vertex
                               baseInstance:di.base_instance];
                break;
            }
            case VMIA_GPU_CMD_DRAW_INDIRECT: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdDrawIndirect)) break;
                VmiaGpuCmdDrawIndirect di;
                memcpy(&di, cmd, sizeof(di));
                HostMetalBuffer *ind = kernel_gpu_lookup(gctx, di.indirect_buffer, VMIA_GPU_OBJ_BUFFER);
                if (!ind || !ind->buffer) break;
                [renc drawPrimitives:(MTLPrimitiveType)di.primitive_type
                      indirectBuffer:ind->buffer
                indirectBufferOffset:(NSUInteger)di.indirect_offset];
                break;
            }
            case VMIA_GPU_CMD_DRAW_INDEXED_INDIRECT: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdDrawIndexedIndirect)) break;
                VmiaGpuCmdDrawIndexedIndirect di;
                memcpy(&di, cmd, sizeof(di));
                HostMetalBuffer *ib = kernel_gpu_lookup(gctx, di.index_buffer, VMIA_GPU_OBJ_BUFFER);
                HostMetalBuffer *ind = kernel_gpu_lookup(gctx, di.indirect_buffer, VMIA_GPU_OBJ_BUFFER);
                if (!ib || !ib->buffer || !ind || !ind->buffer) break;
                [renc drawIndexedPrimitives:(MTLPrimitiveType)di.primitive_type
                                  indexType:(MTLIndexType)di.index_type
                                indexBuffer:ib->buffer
                          indexBufferOffset:(NSUInteger)di.index_offset
                             indirectBuffer:ind->buffer
                       indirectBufferOffset:(NSUInteger)di.indirect_offset];
                break;
            }
            case VMIA_GPU_CMD_BLIT_COPY_BUF_TO_BUF: {
                if (renc) { [renc endEncoding]; renc = nil; }
                if (cenc) { [cenc endEncoding]; cenc = nil; }
                if (hdr.size < sizeof(VmiaGpuCmdBlitCopyBuf)) break;
                VmiaGpuCmdBlitCopyBuf bc;
                memcpy(&bc, cmd, sizeof(bc));
                HostMetalBuffer *sb = kernel_gpu_lookup(gctx, bc.src_buffer, VMIA_GPU_OBJ_BUFFER);
                HostMetalBuffer *db = kernel_gpu_lookup(gctx, bc.dst_buffer, VMIA_GPU_OBJ_BUFFER);
                if (!sb || !db || !sb->buffer || !db->buffer) break;
                if (!benc) benc = [cb blitCommandEncoder];
                [benc copyFromBuffer:sb->buffer sourceOffset:(NSUInteger)bc.src_offset
                            toBuffer:db->buffer destinationOffset:(NSUInteger)bc.dst_offset
                                size:(NSUInteger)bc.size];
                break;
            }
            case VMIA_GPU_CMD_BLIT_FILL_BUF: {
                if (renc) { [renc endEncoding]; renc = nil; }
                if (cenc) { [cenc endEncoding]; cenc = nil; }
                if (hdr.size < sizeof(VmiaGpuCmdBlitFillBuf)) break;
                VmiaGpuCmdBlitFillBuf bf;
                memcpy(&bf, cmd, sizeof(bf));
                HostMetalBuffer *db = kernel_gpu_lookup(gctx, bf.buffer, VMIA_GPU_OBJ_BUFFER);
                if (!db || !db->buffer) break;
                if (!benc) benc = [cb blitCommandEncoder];
                [benc fillBuffer:db->buffer range:NSMakeRange((NSUInteger)bf.offset, (NSUInteger)bf.length)
                           value:(uint8_t)bf.value];
                break;
            }
            case VMIA_GPU_CMD_BLIT_COPY_TEX_TO_TEX: {
                if (renc) { [renc endEncoding]; renc = nil; }
                if (cenc) { [cenc endEncoding]; cenc = nil; }
                if (hdr.size < sizeof(VmiaGpuCmdBlitCopyTex)) break;
                VmiaGpuCmdBlitCopyTex bt;
                memcpy(&bt, cmd, sizeof(bt));
                HostMetalTexture *st = kernel_gpu_lookup(gctx, bt.src_texture, VMIA_GPU_OBJ_TEXTURE);
                HostMetalTexture *dt = kernel_gpu_lookup(gctx, bt.dst_texture, VMIA_GPU_OBJ_TEXTURE);
                if (!st || !dt || !st->texture || !dt->texture) break;
                if (!benc) benc = [cb blitCommandEncoder];
                if (bt.slice_count > 0 && bt.level_count > 0) {
                    [benc copyFromTexture:st->texture
                              sourceSlice:bt.src_slice
                              sourceLevel:bt.src_level
                                toTexture:dt->texture
                         destinationSlice:bt.dst_slice
                         destinationLevel:bt.dst_level
                               sliceCount:bt.slice_count
                               levelCount:bt.level_count];
                } else if (bt.width && bt.height) {
                    [benc copyFromTexture:st->texture
                              sourceSlice:bt.src_slice
                              sourceLevel:bt.src_level
                             sourceOrigin:MTLOriginMake(bt.src_x, bt.src_y, bt.src_z)
                               sourceSize:MTLSizeMake(bt.width, bt.height, bt.depth ? bt.depth : 1)
                                toTexture:dt->texture
                         destinationSlice:bt.dst_slice
                         destinationLevel:bt.dst_level
                        destinationOrigin:MTLOriginMake(bt.dst_x, bt.dst_y, bt.dst_z)];
                }
                metal_surface_list_add(&written, dt);
                break;
            }
            case VMIA_GPU_CMD_BLIT_COPY_BUF_TO_TEX: {
                if (renc) { [renc endEncoding]; renc = nil; }
                if (cenc) { [cenc endEncoding]; cenc = nil; }
                if (hdr.size < sizeof(VmiaGpuCmdBlitBufTex)) break;
                VmiaGpuCmdBlitBufTex bt;
                memcpy(&bt, cmd, sizeof(bt));
                HostMetalBuffer *sb = kernel_gpu_lookup(gctx, bt.buffer, VMIA_GPU_OBJ_BUFFER);
                HostMetalTexture *dt = kernel_gpu_lookup(gctx, bt.texture, VMIA_GPU_OBJ_TEXTURE);
                if (!sb || !dt || !sb->buffer || !dt->texture || !bt.width || !bt.height) break;
                if (!benc) benc = [cb blitCommandEncoder];
                [benc copyFromBuffer:sb->buffer
                        sourceOffset:(NSUInteger)bt.buffer_offset
                   sourceBytesPerRow:bt.bytes_per_row
                 sourceBytesPerImage:bt.bytes_per_image
                          sourceSize:MTLSizeMake(bt.width, bt.height, bt.depth ? bt.depth : 1)
                           toTexture:dt->texture
                    destinationSlice:bt.slice
                    destinationLevel:bt.level
                   destinationOrigin:MTLOriginMake(bt.x, bt.y, bt.z)
                             options:(MTLBlitOption)bt.options];
                metal_surface_list_add(&written, dt);
                break;
            }
            case VMIA_GPU_CMD_BLIT_COPY_TEX_TO_BUF: {
                if (renc) { [renc endEncoding]; renc = nil; }
                if (cenc) { [cenc endEncoding]; cenc = nil; }
                if (hdr.size < sizeof(VmiaGpuCmdBlitBufTex)) break;
                VmiaGpuCmdBlitBufTex bt;
                memcpy(&bt, cmd, sizeof(bt));
                HostMetalTexture *st = kernel_gpu_lookup(gctx, bt.texture, VMIA_GPU_OBJ_TEXTURE);
                HostMetalBuffer *db = kernel_gpu_lookup(gctx, bt.buffer, VMIA_GPU_OBJ_BUFFER);
                if (!st || !db || !st->texture || !db->buffer || !bt.width || !bt.height) break;
                if (!benc) benc = [cb blitCommandEncoder];
                [benc copyFromTexture:st->texture
                          sourceSlice:bt.slice
                          sourceLevel:bt.level
                         sourceOrigin:MTLOriginMake(bt.x, bt.y, bt.z)
                           sourceSize:MTLSizeMake(bt.width, bt.height, bt.depth ? bt.depth : 1)
                             toBuffer:db->buffer
                    destinationOffset:(NSUInteger)bt.buffer_offset
               destinationBytesPerRow:bt.bytes_per_row
             destinationBytesPerImage:bt.bytes_per_image
                              options:(MTLBlitOption)bt.options];
                break;
            }
            case VMIA_GPU_CMD_BLIT_GENERATE_MIPMAPS: {
                if (renc) { [renc endEncoding]; renc = nil; }
                if (cenc) { [cenc endEncoding]; cenc = nil; }
                if (hdr.size < sizeof(VmiaGpuCmdHandle)) break;
                VmiaGpuCmdHandle ch;
                memcpy(&ch, cmd, sizeof(ch));
                HostMetalTexture *ht = kernel_gpu_lookup(gctx, ch.handle, VMIA_GPU_OBJ_TEXTURE);
                if (!ht || !ht->texture || ht->texture.mipmapLevelCount <= 1) break;
                if (!benc) benc = [cb blitCommandEncoder];
                [benc generateMipmapsForTexture:ht->texture];
                metal_surface_list_add(&written, ht);
                break;
            }
            case VMIA_GPU_CMD_BEGIN_COMPUTE:
                if (renc) { [renc endEncoding]; renc = nil; }
                if (benc) { [benc endEncoding]; benc = nil; }
                if (!cenc) cenc = [cb computeCommandEncoder];
                break;
            case VMIA_GPU_CMD_END_COMPUTE:
                if (cenc) { [cenc endEncoding]; cenc = nil; }
                break;
            case VMIA_GPU_CMD_SET_COMPUTE_PIPELINE: {
                if (!cenc || hdr.size < sizeof(VmiaGpuCmdHandle)) break;
                VmiaGpuCmdHandle ch;
                memcpy(&ch, cmd, sizeof(ch));
                HostMetalComputePipeline *hp = kernel_gpu_lookup(gctx, ch.handle, VMIA_GPU_OBJ_COMPUTE_PIPELINE);
                if (hp && hp->state) [cenc setComputePipelineState:hp->state];
                break;
            }
            case VMIA_GPU_CMD_SET_THREADGROUP_MEM: {
                if (!cenc || hdr.size < sizeof(VmiaGpuCmdU32Pair)) break;
                VmiaGpuCmdU32Pair pr;
                memcpy(&pr, cmd, sizeof(pr));
                [cenc setThreadgroupMemoryLength:pr.a atIndex:pr.b];
                break;
            }
            case VMIA_GPU_CMD_SET_IMAGEBLOCK_SIZE: {
                if (!cenc || hdr.size < sizeof(VmiaGpuCmdU32Pair)) break;
                VmiaGpuCmdU32Pair pr;
                memcpy(&pr, cmd, sizeof(pr));
                [cenc setImageblockWidth:pr.a height:pr.b];
                break;
            }
            case VMIA_GPU_CMD_SET_STAGE_IN_REGION: {
                if (!cenc || hdr.size < sizeof(VmiaGpuCmdRegion)) break;
                VmiaGpuCmdRegion rg;
                memcpy(&rg, cmd, sizeof(rg));
                [cenc setStageInRegion:MTLRegionMake3D(rg.x, rg.y, rg.z, rg.w, rg.h, rg.d)];
                break;
            }
            case VMIA_GPU_CMD_COMPUTE_BARRIER: {
                if (!cenc || hdr.size < sizeof(VmiaGpuCmdU32)) break;
                VmiaGpuCmdU32 cu;
                memcpy(&cu, cmd, sizeof(cu));
                [cenc memoryBarrierWithScope:(MTLBarrierScope)(cu.value ? cu.value : (MTLBarrierScopeBuffers | MTLBarrierScopeTextures))];
                break;
            }
            case VMIA_GPU_CMD_DISPATCH_THREADGROUPS: {
                if (!cenc || hdr.size < sizeof(VmiaGpuCmdDispatch)) break;
                VmiaGpuCmdDispatch di;
                memcpy(&di, cmd, sizeof(di));
                [cenc dispatchThreadgroups:MTLSizeMake(di.gx, di.gy, di.gz)
                     threadsPerThreadgroup:MTLSizeMake(di.tx, di.ty, di.tz)];
                break;
            }
            case VMIA_GPU_CMD_DISPATCH_THREADS: {
                if (!cenc || hdr.size < sizeof(VmiaGpuCmdDispatch)) break;
                VmiaGpuCmdDispatch di;
                memcpy(&di, cmd, sizeof(di));
                [cenc dispatchThreads:MTLSizeMake(di.gx, di.gy, di.gz)
                threadsPerThreadgroup:MTLSizeMake(di.tx, di.ty, di.tz)];
                break;
            }
            case VMIA_GPU_CMD_DISPATCH_THREADGROUPS_INDIRECT: {
                if (!cenc || hdr.size < sizeof(VmiaGpuCmdDispatchIndirect)) break;
                VmiaGpuCmdDispatchIndirect di;
                memcpy(&di, cmd, sizeof(di));
                HostMetalBuffer *ib = kernel_gpu_lookup(gctx, di.indirect_buffer, VMIA_GPU_OBJ_BUFFER);
                if (!ib || !ib->buffer) break;
                [cenc dispatchThreadgroupsWithIndirectBuffer:ib->buffer
                                        indirectBufferOffset:(NSUInteger)di.indirect_offset
                                       threadsPerThreadgroup:MTLSizeMake(di.tx, di.ty, di.tz)];
                break;
            }
            case VMIA_GPU_CMD_SET_STAGE_IN_REGION_INDIRECT: {
                if (!cenc || hdr.size < sizeof(VmiaGpuCmdStageInIndirect)) break;
                VmiaGpuCmdStageInIndirect si;
                memcpy(&si, cmd, sizeof(si));
                HostMetalBuffer *ib = kernel_gpu_lookup(gctx, si.indirect_buffer, VMIA_GPU_OBJ_BUFFER);
                if (!ib || !ib->buffer) break;
                [cenc setStageInRegionWithIndirectBuffer:ib->buffer
                                    indirectBufferOffset:(NSUInteger)si.indirect_offset];
                break;
            }
            case VMIA_GPU_CMD_UPDATE_FENCE:
            case VMIA_GPU_CMD_WAIT_FENCE: {
                if (hdr.size < sizeof(VmiaGpuCmdFenceOp)) break;
                VmiaGpuCmdFenceOp fo;
                memcpy(&fo, cmd, sizeof(fo));
                HostMetalFence *hf = kernel_gpu_lookup(gctx, fo.fence, VMIA_GPU_OBJ_FENCE);
                if (!hf || !hf->fence) break;
                int is_update = (hdr.op == VMIA_GPU_CMD_UPDATE_FENCE);
                if (fo.encoder_kind == 0 && renc) {
                    if (is_update) [renc updateFence:hf->fence afterStages:(MTLRenderStages)fo.stages];
                    else [renc waitForFence:hf->fence beforeStages:(MTLRenderStages)fo.stages];
                } else if (fo.encoder_kind == 1 && cenc) {
                    if (is_update) [cenc updateFence:hf->fence];
                    else [cenc waitForFence:hf->fence];
                } else if (fo.encoder_kind == 2) {
                    if (renc) { [renc endEncoding]; renc = nil; }
                    if (cenc) { [cenc endEncoding]; cenc = nil; }
                    if (!benc) benc = [cb blitCommandEncoder];
                    if (is_update) [benc updateFence:hf->fence];
                    else [benc waitForFence:hf->fence];
                }
                break;
            }
            case VMIA_GPU_CMD_SET_TILE_BUFFER: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdBindBuffer)) break;
                VmiaGpuCmdBindBuffer bb;
                memcpy(&bb, cmd, sizeof(bb));
                id<MTLBuffer> mbuf = nil;
                if (bb.handle) {
                    HostMetalBuffer *hb = kernel_gpu_lookup(gctx, bb.handle, VMIA_GPU_OBJ_BUFFER);
                    if (!hb || !hb->buffer) break;
                    mbuf = hb->buffer;
                }
                [renc setTileBuffer:mbuf offset:(NSUInteger)bb.offset atIndex:bb.index];
                break;
            }
            case VMIA_GPU_CMD_SET_TILE_BUFFER_OFFSET: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdBindBuffer)) break;
                VmiaGpuCmdBindBuffer bb;
                memcpy(&bb, cmd, sizeof(bb));
                [renc setTileBufferOffset:(NSUInteger)bb.offset atIndex:bb.index];
                break;
            }
            case VMIA_GPU_CMD_SET_TILE_BYTES: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdBindBytes)) break;
                VmiaGpuCmdBindBytes bb;
                memcpy(&bb, cmd, sizeof(bb));
                if (sizeof(bb) + bb.byte_length > hdr.size) break;
                [renc setTileBytes:(cmd + sizeof(bb)) length:bb.byte_length atIndex:bb.index];
                break;
            }
            case VMIA_GPU_CMD_SET_TILE_TEXTURE: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdBindSlot)) break;
                VmiaGpuCmdBindSlot bs;
                memcpy(&bs, cmd, sizeof(bs));
                id<MTLTexture> mtex = nil;
                if (bs.handle) {
                    HostMetalTexture *ht = kernel_gpu_lookup(gctx, bs.handle, VMIA_GPU_OBJ_TEXTURE);
                    if (!ht || !ht->texture) break;
                    mtex = ht->texture;
                }
                [renc setTileTexture:mtex atIndex:bs.index];
                break;
            }
            case VMIA_GPU_CMD_SET_TILE_SAMPLER: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdBindSlot)) break;
                VmiaGpuCmdBindSlot bs;
                memcpy(&bs, cmd, sizeof(bs));
                id<MTLSamplerState> msamp = nil;
                if (bs.handle) {
                    HostMetalSampler *hs = kernel_gpu_lookup(gctx, bs.handle, VMIA_GPU_OBJ_SAMPLER);
                    if (!hs || !hs->state) break;
                    msamp = hs->state;
                }
                int has_lod = 0;
                float lod_min = 0.0f, lod_max = 1000.0f;
                if (hdr.size >= sizeof(VmiaGpuCmdSamplerLod)) {
                    VmiaGpuCmdSamplerLod sl;
                    memcpy(&sl, cmd, sizeof(sl));
                    if (sl.has_lod) { has_lod = 1; lod_min = sl.lod_min; lod_max = sl.lod_max; }
                }
                if (has_lod && msamp) [renc setTileSamplerState:msamp lodMinClamp:lod_min lodMaxClamp:lod_max atIndex:bs.index];
                else [renc setTileSamplerState:msamp atIndex:bs.index];
                break;
            }
            case VMIA_GPU_CMD_SET_RENDER_THREADGROUP_MEM: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdRenderTgMem)) break;
                VmiaGpuCmdRenderTgMem tm;
                memcpy(&tm, cmd, sizeof(tm));
                [renc setThreadgroupMemoryLength:tm.length offset:tm.offset atIndex:tm.index];
                break;
            }
            case VMIA_GPU_CMD_DISPATCH_THREADS_PER_TILE: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdDispatch)) break;
                VmiaGpuCmdDispatch di;
                memcpy(&di, cmd, sizeof(di));
                [renc dispatchThreadsPerTile:MTLSizeMake(di.tx, di.ty, di.tz)];
                break;
            }
            case VMIA_GPU_CMD_SIGNAL_EVENT:
            case VMIA_GPU_CMD_WAIT_EVENT: {
                if (renc) { [renc endEncoding]; renc = nil; }
                if (cenc) { [cenc endEncoding]; cenc = nil; }
                if (benc) { [benc endEncoding]; benc = nil; }
                if (hdr.size < sizeof(VmiaGpuCmdEventOp)) break;
                VmiaGpuCmdEventOp eo;
                memcpy(&eo, cmd, sizeof(eo));
                HostMetalEvent *he = kernel_gpu_lookup(gctx, eo.event, VMIA_GPU_OBJ_EVENT);
                if (!he || !he->event) break;
                if (hdr.op == VMIA_GPU_CMD_SIGNAL_EVENT) [cb encodeSignalEvent:he->event value:eo.value];
                else [cb encodeWaitForEvent:he->event value:eo.value];
                break;
            }
            case VMIA_GPU_CMD_USE_RESOURCE: {
                if (hdr.size < sizeof(VmiaGpuCmdUseResource)) break;
                VmiaGpuCmdUseResource ur;
                memcpy(&ur, cmd, sizeof(ur));
                id<MTLResource> res = nil;
                if (ur.resource_kind == VMIA_GPU_OBJ_BUFFER) {
                    HostMetalBuffer *hb = kernel_gpu_lookup(gctx, ur.resource, VMIA_GPU_OBJ_BUFFER);
                    if (hb) res = hb->buffer;
                } else if (ur.resource_kind == VMIA_GPU_OBJ_TEXTURE) {
                    HostMetalTexture *ht = kernel_gpu_lookup(gctx, ur.resource, VMIA_GPU_OBJ_TEXTURE);
                    if (ht) {
                        res = ht->texture;
                        if (ur.usage & MTLResourceUsageWrite) metal_surface_list_add(&written, ht);
                    }
                }
                if (!res) break;
                if (ur.encoder_kind == 0 && renc) {
                    MTLRenderStages st = ur.stages ? (MTLRenderStages)ur.stages : (MTLRenderStageVertex | MTLRenderStageFragment);
                    [renc useResource:res usage:(MTLResourceUsage)ur.usage stages:st];
                } else if (ur.encoder_kind == 1 && cenc) {
                    [cenc useResource:res usage:(MTLResourceUsage)ur.usage];
                }
                break;
            }
            case VMIA_GPU_CMD_SET_TESSELLATION_FACTOR_BUF: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdTessFactorBuf)) break;
                VmiaGpuCmdTessFactorBuf tf;
                memcpy(&tf, cmd, sizeof(tf));
                id<MTLBuffer> mbuf = nil;
                if (tf.buffer) {
                    HostMetalBuffer *hb = kernel_gpu_lookup(gctx, tf.buffer, VMIA_GPU_OBJ_BUFFER);
                    if (hb) mbuf = hb->buffer;
                }
                [renc setTessellationFactorBuffer:mbuf offset:(NSUInteger)tf.offset instanceStride:tf.instance_stride];
                break;
            }
            case VMIA_GPU_CMD_SET_TESSELLATION_FACTOR_SCALE: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdFloat)) break;
                VmiaGpuCmdFloat cf;
                memcpy(&cf, cmd, sizeof(cf));
                [renc setTessellationFactorScale:cf.scale];
                break;
            }
            case VMIA_GPU_CMD_DRAW_PATCHES: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdDrawPatches)) break;
                VmiaGpuCmdDrawPatches dp;
                memcpy(&dp, cmd, sizeof(dp));
                id<MTLBuffer> pib = nil;
                if (dp.patch_index_buffer) {
                    HostMetalBuffer *hb = kernel_gpu_lookup(gctx, dp.patch_index_buffer, VMIA_GPU_OBJ_BUFFER);
                    if (hb) pib = hb->buffer;
                }
                [renc drawPatches:dp.number_of_patch_control_points
                       patchStart:dp.patch_start
                       patchCount:dp.patch_count
                 patchIndexBuffer:pib
           patchIndexBufferOffset:(NSUInteger)dp.patch_index_offset
                    instanceCount:dp.instance_count ? dp.instance_count : 1
                     baseInstance:dp.base_instance];
                break;
            }
            case VMIA_GPU_CMD_DRAW_INDEXED_PATCHES: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdDrawPatches)) break;
                VmiaGpuCmdDrawPatches dp;
                memcpy(&dp, cmd, sizeof(dp));
                id<MTLBuffer> pib = nil, cpib = nil;
                if (dp.patch_index_buffer) {
                    HostMetalBuffer *hb = kernel_gpu_lookup(gctx, dp.patch_index_buffer, VMIA_GPU_OBJ_BUFFER);
                    if (hb) pib = hb->buffer;
                }
                if (dp.control_point_index_buffer) {
                    HostMetalBuffer *hb = kernel_gpu_lookup(gctx, dp.control_point_index_buffer, VMIA_GPU_OBJ_BUFFER);
                    if (hb) cpib = hb->buffer;
                }
                if (!cpib) break;
                [renc drawIndexedPatches:dp.number_of_patch_control_points
                              patchStart:dp.patch_start
                              patchCount:dp.patch_count
                        patchIndexBuffer:pib
                  patchIndexBufferOffset:(NSUInteger)dp.patch_index_offset
                 controlPointIndexBuffer:cpib
           controlPointIndexBufferOffset:(NSUInteger)dp.control_point_index_offset
                           instanceCount:dp.instance_count ? dp.instance_count : 1
                            baseInstance:dp.base_instance];
                break;
            }
            case VMIA_GPU_CMD_SET_VERTEX_AMP_COUNT: {
                if (!renc || hdr.size < sizeof(VmiaGpuCmdVertexAmp)) break;
                VmiaGpuCmdVertexAmp va;
                memcpy(&va, cmd, sizeof(va));
                uint32_t cnt = va.count > 4 ? 4 : va.count;
                if (va.has_mappings && cnt > 0) {
                    MTLVertexAmplificationViewMapping vm[4];
                    for (uint32_t i = 0; i < cnt; ++i) {
                        vm[i].viewportArrayIndexOffset = va.viewport_indices[i];
                        vm[i].renderTargetArrayIndexOffset = va.rt_array_indices[i];
                    }
                    [renc setVertexAmplificationCount:cnt viewMappings:vm];
                } else {
                    [renc setVertexAmplificationCount:cnt viewMappings:NULL];
                }
                break;
            }
            case VMIA_GPU_CMD_SET_VISIBLE_FUNC_TABLE: {
                if (hdr.size < sizeof(VmiaGpuCmdBindVft)) break;
                VmiaGpuCmdBindVft bv;
                memcpy(&bv, cmd, sizeof(bv));
                id<MTLVisibleFunctionTable> tbl = nil;
                if (bv.table) {
                    HostMetalVft *hv = kernel_gpu_lookup(gctx, bv.table, VMIA_GPU_OBJ_VISIBLE_FUNC_TABLE);
                    if (hv) tbl = hv->table;
                }
                if (bv.stage == 0 && renc) [renc setVertexVisibleFunctionTable:tbl atBufferIndex:bv.index];
                else if (bv.stage == 1 && renc) [renc setFragmentVisibleFunctionTable:tbl atBufferIndex:bv.index];
                else if (bv.stage == 2 && cenc) [cenc setVisibleFunctionTable:tbl atBufferIndex:bv.index];
                else if (bv.stage == 3 && renc) [renc setTileVisibleFunctionTable:tbl atBufferIndex:bv.index];
                break;
            }
            case VMIA_GPU_CMD_EXEC_ICB: {
                if (hdr.size < sizeof(VmiaGpuCmdExecIcb)) break;
                VmiaGpuCmdExecIcb ei;
                memcpy(&ei, cmd, sizeof(ei));
                HostMetalIcb *hi = kernel_gpu_lookup(gctx, ei.icb, VMIA_GPU_OBJ_ICB);
                if (!hi || !hi->icb) break;
                if (ei.indirect_buffer) {
                    HostMetalBuffer *ib = kernel_gpu_lookup(gctx, ei.indirect_buffer, VMIA_GPU_OBJ_BUFFER);
                    if (!ib || !ib->buffer) break;
                    if (ei.encoder_kind == 0 && renc)
                        [renc executeCommandsInBuffer:hi->icb indirectBuffer:ib->buffer indirectBufferOffset:(NSUInteger)ei.indirect_offset];
                    else if (ei.encoder_kind == 1 && cenc)
                        [cenc executeCommandsInBuffer:hi->icb indirectBuffer:ib->buffer indirectBufferOffset:(NSUInteger)ei.indirect_offset];
                } else {
                    if (ei.encoder_kind == 0 && renc)
                        [renc executeCommandsInBuffer:hi->icb withRange:NSMakeRange(ei.range_loc, ei.range_len)];
                    else if (ei.encoder_kind == 1 && cenc)
                        [cenc executeCommandsInBuffer:hi->icb withRange:NSMakeRange(ei.range_loc, ei.range_len)];
                }
                break;
            }
            case VMIA_GPU_CMD_RESET_ICB:
            case VMIA_GPU_CMD_OPT_ICB: {
                if (renc) { [renc endEncoding]; renc = nil; }
                if (cenc) { [cenc endEncoding]; cenc = nil; }
                if (hdr.size < sizeof(VmiaGpuCmdCopyIcb)) break;
                VmiaGpuCmdCopyIcb ci;
                memcpy(&ci, cmd, sizeof(ci));
                HostMetalIcb *hi = kernel_gpu_lookup(gctx, ci.src_icb, VMIA_GPU_OBJ_ICB);
                if (!hi || !hi->icb) break;
                if (!benc) benc = [cb blitCommandEncoder];
                if (hdr.op == VMIA_GPU_CMD_RESET_ICB)
                    [benc resetCommandsInBuffer:hi->icb withRange:NSMakeRange(ci.src_loc, ci.src_len)];
                else
                    [benc optimizeIndirectCommandBuffer:hi->icb withRange:NSMakeRange(ci.src_loc, ci.src_len)];
                break;
            }
            case VMIA_GPU_CMD_COPY_ICB: {
                if (renc) { [renc endEncoding]; renc = nil; }
                if (cenc) { [cenc endEncoding]; cenc = nil; }
                if (hdr.size < sizeof(VmiaGpuCmdCopyIcb)) break;
                VmiaGpuCmdCopyIcb ci;
                memcpy(&ci, cmd, sizeof(ci));
                HostMetalIcb *si = kernel_gpu_lookup(gctx, ci.src_icb, VMIA_GPU_OBJ_ICB);
                HostMetalIcb *di = kernel_gpu_lookup(gctx, ci.dst_icb, VMIA_GPU_OBJ_ICB);
                if (!si || !di || !si->icb || !di->icb) break;
                if (!benc) benc = [cb blitCommandEncoder];
                [benc copyIndirectCommandBuffer:si->icb sourceRange:NSMakeRange(ci.src_loc, ci.src_len)
                                    destination:di->icb destinationIndex:ci.dst_idx];
                break;
            }
            default:
                break;
            }
        }
        if (renc) { [renc endEncoding]; renc = nil; }
        if (cenc) { [cenc endEncoding]; cenc = nil; }

        // GPU-DMA copy rendered private textures directly into zero-copy guest IOSurface backing pages (0 CPU memcpy!).
        if (ctx->fallback_surface_count > 0 && written.count > 0) {
            for (uint32_t i = 0; i < written.count; ++i) {
                HostMetalTexture *ht = written.items[i];
                if (!ht || !ht->texture || !ht->backing_buffer) continue;
                if (!benc) benc = [cb blitCommandEncoder];
                [benc copyFromTexture:ht->texture
                          sourceSlice:0
                          sourceLevel:0
                         sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(ht->width, ht->height, 1)
                             toBuffer:ht->backing_buffer
                    destinationOffset:0
               destinationBytesPerRow:ht->bytes_per_row
             destinationBytesPerImage:ht->pixels_size];
            }
        }
        if (benc) { [benc endEncoding]; benc = nil; }

        uint64_t my_fence = fence_out ? *fence_out : ctx->last_fence + 1;
        HostMetalFenceState *fs = ctx->fence_state;
        if (fs) {
            // Proxied mode with lock-free shared fence page: pipeline ALL submits (including
            // IOSurface renders) onto the GPU without stalling GPU_IPC_SUBMIT. Both
            // VMIAMetal completion handlers and kernel_darwin_surface_send() flush via
            // the shared fence page before exposing pixels to the CPU or CARenderServer.
            metal_fence_state_retain(fs);
            [cb addCompletedHandler:^(id<MTLCommandBuffer> doneCb) {
                (void)doneCb;
                metal_fence_signal(fs, my_fence);
                metal_fence_state_release(fs);
            }];
            [cb commit];
            pthread_mutex_lock(&ctx->cmd_lock);
            ctx->last_cmd = cb;
            pthread_mutex_unlock(&ctx->cmd_lock);
        } else if (written.count > 0) {
            // Standalone direct Metal fallback: wait synchronously for IOSurface writes.
            [cb commit];
            [cb waitUntilCompleted];
            vmia_gpu_metal_flush_surfaces();
            pthread_mutex_lock(&ctx->cmd_lock);
            ctx->last_cmd = nil;
            pthread_mutex_unlock(&ctx->cmd_lock);
        } else {
            [cb commit];
            pthread_mutex_lock(&ctx->cmd_lock);
            ctx->last_cmd = cb;
            pthread_mutex_unlock(&ctx->cmd_lock);
        }
        ctx->last_fence = my_fence;
        static int trace_gpu = -1;
        static int trace_dump_count = 0;
        static int trace_ws_big_count = 0;
        if (trace_gpu < 0) trace_gpu = getenv("VMIA_GPU_TRACE") ? 1 : 0;
        if (trace_gpu && written.count > 0) {
            [cb waitUntilCompleted];
            int is_ws_big = (written.items[0] && written.items[0]->width == 1280 && cmd_len > 2000);
            for (uint32_t i = 0; i < written.count; ++i) {
                HostMetalTexture *ht = written.items[i];
                if (!ht || !ht->backing_buffer) continue;
                const uint32_t *px = (const uint32_t *)[ht->backing_buffer contents];
                uint32_t nb = 0, total = ht->width * ht->height;
                if (px && ht->pixels_size >= (uint64_t)total * 4) {
                    for (uint32_t p = 0; p < total; ++p) if (px[p] & 0x00ffffffu) ++nb;
                } else if (px && ht->pixels_size > 0) {
                    const uint8_t *bp = (const uint8_t *)px;
                    for (uint64_t p = 0; p < ht->pixels_size; ++p) if (bp[p]) ++nb;
                }
                fprintf(stderr, "[vmia-gpu-trace] submit cmd_len=%zu written %ux%u fmt=%u nb=%u/%u err=%s\n",
                        cmd_len, ht->width, ht->height, (unsigned)ht->texture.pixelFormat, nb, total,
                        cb.error ? cb.error.localizedDescription.UTF8String : "ok");
            }
            if (trace_dump_count < 4 || (is_ws_big && trace_ws_big_count < 2)) {
                if (is_ws_big) trace_ws_big_count++; else trace_dump_count++;
                const uint8_t *dp = (const uint8_t *)cmd_bytes;
                size_t doff = 0;
                while (dp && doff + sizeof(VmiaGpuCmdHeader) <= cmd_len) {
                    VmiaGpuCmdHeader dh;
                    memcpy(&dh, dp + doff, sizeof(dh));
                    if (dh.size < sizeof(dh) || doff + dh.size > cmd_len) break;
                    fprintf(stderr, "  cmd op=%u sz=%u", dh.op, dh.size);
                    if (dh.op == VMIA_GPU_CMD_BEGIN_RENDER_PASS && dh.size >= sizeof(VmiaGpuCmdBeginRenderPass)) {
                        VmiaGpuCmdBeginRenderPass rp; memcpy(&rp, dp + doff, sizeof(rp));
                        HostMetalTexture *ct = rp.color_count ? kernel_gpu_lookup(gctx, rp.colors[0].texture, VMIA_GPU_OBJ_TEXTURE) : NULL;
                        uint32_t c0_nz = 0;
                        if (ct && ct->texture && ct->texture.storageMode == MTLStorageModeShared && ct->width <= 512 && ct->height <= 512) {
                            size_t bpp = (ct->texture.pixelFormat == 25 || ct->texture.pixelFormat == 30) ? 2 : 4;
                            size_t rbytes = ct->width * bpp;
                            uint8_t *tmp = calloc(1, rbytes * ct->height);
                            if (tmp) {
                                @try {
                                    [ct->texture getBytes:tmp bytesPerRow:rbytes fromRegion:MTLRegionMake2D(0, 0, ct->width, ct->height) mipmapLevel:0];
                                    for (size_t bi = 0; bi < rbytes * ct->height; ++bi) if (tmp[bi]) ++c0_nz;
                                } @catch (NSException *ex) { (void)ex; }
                                free(tmp);
                            }
                        }
                        fprintf(stderr, " rp(cc=%u c0=%u(%ux%u fmt=%u sc=%u ld=%u st=%u res=%u nz=%u) c1=%u d=%u s=%u)",
                                rp.color_count, rp.colors[0].texture, ct ? ct->width : 0, ct ? ct->height : 0,
                                ct && ct->texture ? (unsigned)ct->texture.pixelFormat : 0,
                                ct && ct->texture ? (unsigned)ct->texture.sampleCount : 0,
                                rp.colors[0].load_action, rp.colors[0].store_action, rp.colors[0].resolve_texture,
                                c0_nz, rp.color_count > 1 ? rp.colors[1].texture : 0,
                                rp.depth_texture, rp.stencil_texture);
                    } else if (dh.op == VMIA_GPU_CMD_SET_VIEWPORT && dh.size >= sizeof(VmiaGpuCmdViewport)) {
                        VmiaGpuCmdViewport v; memcpy(&v, dp + doff, sizeof(v));
                        fprintf(stderr, " vp=(%.1f,%.1f %.1fx%.1f z=%.2f..%.2f)", v.origin_x, v.origin_y, v.width, v.height, v.znear, v.zfar);
                    } else if (dh.op == VMIA_GPU_CMD_SET_SCISSOR && dh.size >= sizeof(VmiaGpuCmdScissor)) {
                        VmiaGpuCmdScissor s; memcpy(&s, dp + doff, sizeof(s));
                        fprintf(stderr, " sc=(%u,%u %ux%u)", s.x, s.y, s.width, s.height);
                    } else if (dh.op == VMIA_GPU_CMD_DRAW_PRIMITIVES && dh.size >= sizeof(VmiaGpuCmdDrawPrimitives)) {
                        VmiaGpuCmdDrawPrimitives d; memcpy(&d, dp + doff, sizeof(d));
                        fprintf(stderr, " draw(type=%u start=%u cnt=%u inst=%u)", d.primitive_type, d.vertex_start, d.vertex_count, d.instance_count);
                    } else if (dh.op == VMIA_GPU_CMD_DRAW_INDEXED && dh.size >= sizeof(VmiaGpuCmdDrawIndexed)) {
                        VmiaGpuCmdDrawIndexed d; memcpy(&d, dp + doff, sizeof(d));
                        HostMetalBuffer *ib = kernel_gpu_lookup(gctx, d.index_buffer, VMIA_GPU_OBJ_BUFFER);
                        uint16_t idx4[4] = {0};
                        if (ib && ib->buffer && d.index_buffer_offset + 8 <= ib->length)
                            memcpy(idx4, (const uint8_t *)[ib->buffer contents] + d.index_buffer_offset, 8);
                        fprintf(stderr, " drawIdx(type=%u cnt=%u it=%u ib=%u off=%llu inst=%u bv=%d idx=[%u,%u,%u,%u])",
                                d.primitive_type, d.index_count, d.index_type, d.index_buffer, (unsigned long long)d.index_buffer_offset,
                                d.instance_count, d.base_vertex, idx4[0], idx4[1], idx4[2], idx4[3]);
                    } else if (dh.op == VMIA_GPU_CMD_SET_RENDER_PIPELINE && dh.size >= sizeof(VmiaGpuCmdHandle)) {
                        VmiaGpuCmdHandle h; memcpy(&h, dp + doff, sizeof(h));
                        fprintf(stderr, " pipe=%u", h.handle);
                    } else if ((dh.op == VMIA_GPU_CMD_SET_VERTEX_BUFFER || dh.op == VMIA_GPU_CMD_SET_FRAGMENT_BUFFER) && dh.size >= sizeof(VmiaGpuCmdBindBuffer)) {
                        VmiaGpuCmdBindBuffer b; memcpy(&b, dp + doff, sizeof(b));
                        HostMetalBuffer *hb = kernel_gpu_lookup(gctx, b.handle, VMIA_GPU_OBJ_BUFFER);
                        uint32_t w4[4] = {0};
                        if (hb && hb->buffer && b.offset + 16 <= hb->length)
                            memcpy(w4, (const uint8_t *)[hb->buffer contents] + b.offset, 16);
                        fprintf(stderr, " buf=%u idx=%u off=%llu w=[%08x,%08x,%08x,%08x]", b.handle, b.index, (unsigned long long)b.offset, w4[0], w4[1], w4[2], w4[3]);
                    } else if ((dh.op == VMIA_GPU_CMD_SET_VERTEX_BUFFER_OFFSET || dh.op == VMIA_GPU_CMD_SET_FRAGMENT_BUFFER_OFFSET) && dh.size >= sizeof(VmiaGpuCmdBindBuffer)) {
                        VmiaGpuCmdBindBuffer b; memcpy(&b, dp + doff, sizeof(b));
                        fprintf(stderr, " boff idx=%u off=%llu", b.index, (unsigned long long)b.offset);
                    } else if ((dh.op == VMIA_GPU_CMD_SET_FRAGMENT_TEXTURE || dh.op == VMIA_GPU_CMD_SET_VERTEX_TEXTURE) && dh.size >= sizeof(VmiaGpuCmdBindSlot)) {
                        VmiaGpuCmdBindSlot b; memcpy(&b, dp + doff, sizeof(b));
                        HostMetalTexture *ht = kernel_gpu_lookup(gctx, b.handle, VMIA_GPU_OBJ_TEXTURE);
                        uint32_t snb = 0;
                        if (ht && ht->backing_buffer) {
                            const uint32_t *spx = (const uint32_t *)[ht->backing_buffer contents];
                            uint32_t stot = ht->width * ht->height;
                            if (spx && ht->pixels_size >= (uint64_t)stot * 4) {
                                for (uint32_t sp = 0; sp < stot; ++sp) if (spx[sp] & 0x00ffffffu) ++snb;
                            }
                        }
                        fprintf(stderr, " tex=%u(%ux%u surf=%d nb=%u) idx=%u", b.handle, ht ? ht->width : 0, ht ? ht->height : 0, ht && ht->backing_buffer ? 1 : 0, snb, b.index);
                    }
                    fprintf(stderr, "\n");
                    doff += dh.size;
                }
            }
            fflush(stderr);
        }
        return 0;
        } @catch (NSException *ex) {
            gpu_diag_log("[vmia-gpu] submit exception: %s: %s\n", ex.name.UTF8String, ex.reason.UTF8String);
            if (renc) { [renc endEncoding]; renc = nil; }
            if (cenc) { [cenc endEncoding]; cenc = nil; }
            if (benc) { [benc endEncoding]; benc = nil; }
            return -1;
        }
    }
}

int darwin_host_metal_is_idle(void *vctx) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx) return 1;
    pthread_mutex_lock(&ctx->cmd_lock);
    int idle = (ctx->last_cmd == nil);
    pthread_mutex_unlock(&ctx->cmd_lock);
    return idle;
}

static int metal_wait_fence(void *vctx, uint64_t fence) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    if (!ctx) return -1;
    (void)fence;
    @autoreleasepool {
        metal_wait_last_cmd(ctx);
        vmia_gpu_metal_flush_surfaces();
    }
    return 0;
}

static uint32_t metal_get_function_type(void *vctx, void *lib_obj, const char *name) {
    (void)vctx;
    HostMetalLibrary *hl = (HostMetalLibrary *)lib_obj;
    if (!hl || !hl->library || !name || !*name) return 0;
    @autoreleasepool {
        NSString *ns = [NSString stringWithUTF8String:name];
        if (!ns) return 0;
        id<MTLFunction> fn = [hl->library newFunctionWithName:ns];
        if (!fn) return 0;
        return (uint32_t)fn.functionType;
    }
}

static int metal_texture_upload(void *vctx, void *tex_obj, const VmiaGpuTexUploadDesc *desc, const void *pixels) {
    (void)vctx;
    HostMetalTexture *ht = (HostMetalTexture *)tex_obj;
    if (!ht || !ht->texture || !desc || !pixels || !desc->width || !desc->height) return -1;
    @autoreleasepool {
        @try {
            uint32_t d = desc->depth ? desc->depth : 1;
            MTLRegion region = MTLRegionMake3D(desc->x, desc->y, desc->z, desc->width, desc->height, d);
            [ht->texture replaceRegion:region
                           mipmapLevel:desc->level
                                 slice:desc->slice
                             withBytes:pixels
                           bytesPerRow:desc->bytes_per_row
                         bytesPerImage:desc->bytes_per_image];
            return 0;
        } @catch (NSException *ex) {
            gpu_diag_log("[vmia-gpu] texUpload exception (fmt=%u %ux%u bpr=%u): %s: %s\n",
                         (unsigned)ht->texture.pixelFormat, desc->width, desc->height, desc->bytes_per_row,
                         ex.name.UTF8String, ex.reason.UTF8String);
            return -1;
        }
    }
}

static int metal_texture_read(void *vctx, void *tex_obj, const VmiaGpuTexUploadDesc *desc, void *out_pixels) {
    HostMetalContext *ctx = (HostMetalContext *)vctx;
    HostMetalTexture *ht = (HostMetalTexture *)tex_obj;
    if (!ht || !ht->texture || !desc || !out_pixels || !desc->width || !desc->height) return -1;
    @autoreleasepool {
        if (ctx) metal_wait_last_cmd(ctx);
        @try {
            uint32_t d = desc->depth ? desc->depth : 1;
            MTLRegion region = MTLRegionMake3D(desc->x, desc->y, desc->z, desc->width, desc->height, d);
            [ht->texture getBytes:out_pixels
                      bytesPerRow:desc->bytes_per_row
                    bytesPerImage:desc->bytes_per_image
                       fromRegion:region
                      mipmapLevel:desc->level
                            slice:desc->slice];
            return 0;
        } @catch (NSException *ex) {
            gpu_diag_log("[vmia-gpu] texUpload exception (fmt=%u %ux%u bpr=%u): %s: %s\n",
                         (unsigned)ht->texture.pixelFormat, desc->width, desc->height, desc->bytes_per_row,
                         ex.name.UTF8String, ex.reason.UTF8String);
            return -1;
        }
    }
}

int darwin_host_metal_write_buffer(void *buf_obj, const void *data, size_t len) {
    HostMetalBuffer *hb = (HostMetalBuffer *)buf_obj;
    if (!hb || !hb->buffer || !data || !len) return -1;
    size_t max_len = hb->buffer.length;
    if (len > max_len) len = max_len;
    void *dst = [hb->buffer contents];
    if (!dst) return -1;
    memcpy(dst, data, len);
    return 0;
}

int darwin_host_metal_read_buffer(void *buf_obj, void *data, size_t len, size_t *out_len) {
    HostMetalBuffer *hb = (HostMetalBuffer *)buf_obj;
    if (!hb || !hb->buffer || !data || !len) return -1;
    size_t max_len = hb->buffer.length;
    if (len > max_len) len = max_len;
    const void *src = [hb->buffer contents];
    if (!src) return -1;
    memcpy(data, src, len);
    if (out_len) *out_len = len;
    return 0;
}

const KernelGpuBackend darwin_host_metal_backend = {
    .name = "darwin-metal",
    .context_create = metal_context_create,
    .context_destroy = metal_context_destroy,
    .get_caps = metal_get_caps,
    .buffer_create = metal_buffer_create,
    .texture_create = metal_texture_create,
    .library_create = metal_library_create,
    .library_create_opts = metal_library_create_opts,
    .stitched_library_create = metal_stitched_library_create,
    .library_get_functions = metal_library_get_functions,
    .get_function_type = metal_get_function_type,
    .function_create = metal_function_create,
    .render_pipeline_create = metal_render_pipeline_create,
    .tile_pipeline_create = metal_tile_pipeline_create,
    .compute_pipeline_create = metal_compute_pipeline_create,
    .pipeline_get_info = metal_pipeline_get_info,
    .sampler_create = metal_sampler_create,
    .depth_stencil_create = metal_depth_stencil_create,
    .fence_create = metal_fence_create,
    .event_create = metal_event_create,
    .event_op = metal_event_op,
    .vft_create = metal_vft_create,
    .func_handle_get = metal_func_handle_get,
    .vft_set_func = metal_vft_set_func,
    .icb_create = metal_icb_create,
    .object_destroy = metal_object_destroy,
    .submit = metal_submit,
    .wait_fence = metal_wait_fence,
    .texture_upload = metal_texture_upload,
    .texture_read = metal_texture_read,
};
