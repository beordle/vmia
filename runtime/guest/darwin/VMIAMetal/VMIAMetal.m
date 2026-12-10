#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <stdlib.h>
#import <string.h>

#include "core/gpu/gpu.h"

// Private base classes exported by /System/Library/Frameworks/Metal.framework
@interface _MTLObjectWithLabel : NSObject
@property (copy, nullable) NSString *label;
@end

@interface _MTLDevice : NSObject
- (instancetype)init;
@end

@interface _MTLCommandQueue : _MTLObjectWithLabel
- (instancetype)initWithDevice:(id<MTLDevice>)device descriptor:(MTLCommandQueueDescriptor *)descriptor;
@end

@interface _MTLCommandBuffer : _MTLObjectWithLabel
- (instancetype)initWithQueue:(id<MTLCommandQueue>)queue retainedReferences:(BOOL)retainedReferences;
- (void)didScheduleWithStartTime:(unsigned long long)start endTime:(unsigned long long)end error:(NSError *)error;
- (void)didCompleteWithStartTime:(unsigned long long)start endTime:(unsigned long long)end error:(NSError *)error;
@end

@interface _MTLCommandEncoder : _MTLObjectWithLabel
- (instancetype)initWithCommandBuffer:(id<MTLCommandBuffer>)commandBuffer;
- (void)endEncoding;
@end

@interface _MTLSamplerState : NSObject
- (instancetype)initWithDevice:(id<MTLDevice>)device samplerDescriptor:(MTLSamplerDescriptor *)descriptor;
@end

@interface _MTLDepthStencilState : NSObject
- (instancetype)initWithDevice:(id<MTLDevice>)device depthStencilDescriptor:(MTLDepthStencilDescriptor *)descriptor;
@end

@class VMIAMetalDevice;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

@interface VMIAMetalBuffer : _MTLObjectWithLabel <MTLBuffer> {
    @public
    __weak VMIAMetalDevice *_device;
    uint32_t _handle;
    void *_bytes;
    NSUInteger _length;
    MTLResourceOptions _options;
    BOOL _ownsBytes;
}
@end

@interface VMIAMetalTexture : _MTLObjectWithLabel <MTLTexture> {
    @public
    __weak VMIAMetalDevice *_device;
    uint32_t _handle;
    MTLTextureDescriptor *_desc;
    IOSurfaceRef _surface;
    NSUInteger _plane;
    void *_pixels;
    NSUInteger _bytesPerRow;
}
@end

@interface VMIAMetalCommandQueue : _MTLCommandQueue <MTLCommandQueue> {
    @public
    VMIAMetalDevice *_vmiaDevice;
}
@end

@interface VMIAMetalCommandBuffer : _MTLCommandBuffer <MTLCommandBuffer> {
    @public
    VMIAMetalCommandQueue *_vmiaQueue;
    uint64_t _fence;
    MTLCommandBufferStatus _vmiaStatus;
}
@end

@interface VMIAMetalRenderEncoder : _MTLCommandEncoder <MTLRenderCommandEncoder>
@end

@interface VMIAMetalBlitEncoder : _MTLCommandEncoder <MTLBlitCommandEncoder>
@end

@interface VMIAMetalComputeEncoder : _MTLCommandEncoder <MTLComputeCommandEncoder>
@end

@interface VMIAMetalSamplerState : _MTLSamplerState <MTLSamplerState>
@end

@interface VMIAMetalDepthStencilState : _MTLDepthStencilState <MTLDepthStencilState>
@end

@interface VMIAMetalDevice : _MTLDevice <MTLDevice> {
    @public
    io_service_t _acceleratorPort;
    io_connect_t _connect;
    id _acceleratorService;
    VmiaGpuCaps _caps;
    NSString *_name;
}
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
- (instancetype)initWithAcceleratorPort:(io_service_t)port options:(uint64_t)options;
- (instancetype)initWithAcceleratorPort:(io_service_t)port simultaneousInstances:(unsigned long)count;
- (void)destroyHandle:(uint32_t)handle;
- (uint64_t)submitEmptyCommandBuffer;
- (void)waitFence:(uint64_t)fence;
@end

@implementation VMIAMetalBuffer
- (void)dealloc {
    if (_handle) [_device destroyHandle:_handle];
    if (_ownsBytes && _bytes) free(_bytes);
}
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (void *)contents { return _bytes; }
- (NSUInteger)length { return _length; }
- (uint64_t)gpuAddress { return (uint64_t)(uintptr_t)_bytes; }
- (MTLStorageMode)storageMode { return (_options >> 4) & 0xf; }
- (MTLCPUCacheMode)cpuCacheMode { return _options & 0xf; }
- (MTLHazardTrackingMode)hazardTrackingMode { return (_options >> 8) & 0x3; }
- (MTLResourceOptions)resourceOptions { return _options; }
- (void)didModifyRange:(NSRange)range { (void)range; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (NSUInteger)allocatedSize { return _length; }
@end

@implementation VMIAMetalTexture
- (void)dealloc {
    if (_handle) [_device destroyHandle:_handle];
    if (_surface) CFRelease(_surface);
    if (_pixels) free(_pixels);
}
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (MTLTextureType)textureType { return _desc.textureType; }
- (MTLPixelFormat)pixelFormat { return _desc.pixelFormat; }
- (NSUInteger)width { return _desc.width; }
- (NSUInteger)height { return _desc.height; }
- (NSUInteger)depth { return _desc.depth; }
- (NSUInteger)mipmapLevelCount { return _desc.mipmapLevelCount; }
- (NSUInteger)sampleCount { return _desc.sampleCount; }
- (NSUInteger)arrayLength { return _desc.arrayLength; }
- (MTLTextureUsage)usage { return _desc.usage; }
- (MTLStorageMode)storageMode { return _desc.storageMode; }
- (IOSurfaceRef)iosurface { return _surface; }
- (NSUInteger)iosurfacePlane { return _plane; }
- (BOOL)isFramebufferOnly { return NO; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow {
    (void)level;
    if (!pixelBytes) return;
    uint8_t *dst = NULL;
    NSUInteger dstBpr = _bytesPerRow;
    if (_surface) {
        IOSurfaceLock(_surface, 0, NULL);
        dst = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(_surface, _plane);
        dstBpr = IOSurfaceGetBytesPerRowOfPlane(_surface, _plane);
    } else {
        dst = (uint8_t *)_pixels;
    }
    if (dst && dstBpr && bytesPerRow) {
        NSUInteger copyBytes = bytesPerRow < dstBpr ? bytesPerRow : dstBpr;
        for (NSUInteger row = 0; row < region.size.height && region.origin.y + row < _desc.height; ++row) {
            memcpy(dst + (region.origin.y + row) * dstBpr, (const uint8_t *)pixelBytes + row * bytesPerRow, copyBytes);
        }
    }
    if (_surface) IOSurfaceUnlock(_surface, 0, NULL);
}
- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level {
    (void)level;
    if (!pixelBytes) return;
    const uint8_t *src = NULL;
    NSUInteger srcBpr = _bytesPerRow;
    if (_surface) {
        IOSurfaceLock(_surface, kIOSurfaceLockReadOnly, NULL);
        src = (const uint8_t *)IOSurfaceGetBaseAddressOfPlane(_surface, _plane);
        srcBpr = IOSurfaceGetBytesPerRowOfPlane(_surface, _plane);
    } else {
        src = (const uint8_t *)_pixels;
    }
    if (src && srcBpr && bytesPerRow) {
        NSUInteger copyBytes = bytesPerRow < srcBpr ? bytesPerRow : srcBpr;
        for (NSUInteger row = 0; row < region.size.height && region.origin.y + row < _desc.height; ++row) {
            memcpy((uint8_t *)pixelBytes + row * bytesPerRow, src + (region.origin.y + row) * srcBpr, copyBytes);
        }
    }
    if (_surface) IOSurfaceUnlock(_surface, kIOSurfaceLockReadOnly, NULL);
}
@end

@implementation VMIAMetalRenderEncoder
- (void)endEncoding { [super endEncoding]; }
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)p { (void)p; }
- (void)setDepthStencilState:(id<MTLDepthStencilState>)s { (void)s; }
- (void)setViewport:(MTLViewport)v { (void)v; }
- (void)setScissorRect:(MTLScissorRect)r { (void)r; }
- (void)setCullMode:(MTLCullMode)m { (void)m; }
- (void)setFrontFacingWinding:(MTLWinding)w { (void)w; }
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { (void)b; (void)o; (void)i; }
- (void)setVertexBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { (void)b; (void)l; (void)i; }
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { (void)b; (void)o; (void)i; }
- (void)setFragmentBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { (void)b; (void)l; (void)i; }
- (void)setFragmentTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { (void)t; (void)i; }
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i { (void)s; (void)i; }
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c { (void)t; (void)s; (void)c; }
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c instanceCount:(NSUInteger)ic { (void)t; (void)s; (void)c; (void)ic; }
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)c indexType:(MTLIndexType)it indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)io { (void)t; (void)c; (void)it; (void)ib; (void)io; }
@end

@implementation VMIAMetalBlitEncoder
- (void)endEncoding { [super endEncoding]; }
- (void)synchronizeResource:(id<MTLResource>)r { (void)r; }
- (void)fillBuffer:(id<MTLBuffer>)b range:(NSRange)r value:(uint8_t)v {
    if (b && [b contents] && r.location + r.length <= [b length])
        memset((uint8_t *)[b contents] + r.location, v, r.length);
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dso size:(NSUInteger)sz {
    if (src && dst && [src contents] && [dst contents] && so + sz <= [src length] && dso + sz <= [dst length])
        memcpy((uint8_t *)[dst contents] + dso, (const uint8_t *)[src contents] + so, sz);
}
@end

@implementation VMIAMetalComputeEncoder
- (void)endEncoding { [super endEncoding]; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)p { (void)p; }
- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i { (void)b; (void)o; (void)i; }
- (void)setBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i { (void)b; (void)l; (void)i; }
- (void)setTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i { (void)t; (void)i; }
- (void)dispatchThreadgroups:(MTLSize)tg threadsPerThreadgroup:(MTLSize)tptg { (void)tg; (void)tptg; }
@end

@implementation VMIAMetalSamplerState
@end

@implementation VMIAMetalDepthStencilState
@end

@implementation VMIAMetalCommandBuffer
- (id<MTLDevice>)device { return (id<MTLDevice>)_vmiaQueue->_vmiaDevice; }
- (id<MTLCommandQueue>)commandQueue { return (id<MTLCommandQueue>)_vmiaQueue; }
- (MTLCommandBufferStatus)status { return _vmiaStatus; }
- (void)enqueue { if (_vmiaStatus < MTLCommandBufferStatusEnqueued) _vmiaStatus = MTLCommandBufferStatusEnqueued; }
- (void)commit {
    _vmiaStatus = MTLCommandBufferStatusCommitted;
    _fence = [_vmiaQueue->_vmiaDevice submitEmptyCommandBuffer];
    _vmiaStatus = MTLCommandBufferStatusCompleted;
    [self didScheduleWithStartTime:0 endTime:0 error:nil];
    [self didCompleteWithStartTime:0 endTime:0 error:nil];
}
- (void)waitUntilScheduled { [_vmiaQueue->_vmiaDevice waitFence:_fence]; }
- (void)waitUntilCompleted { [_vmiaQueue->_vmiaDevice waitFence:_fence]; }
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {
    (void)d;
    return (id<MTLRenderCommandEncoder>)[[VMIAMetalRenderEncoder alloc] initWithCommandBuffer:(id<MTLCommandBuffer>)self];
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    return (id<MTLBlitCommandEncoder>)[[VMIAMetalBlitEncoder alloc] initWithCommandBuffer:(id<MTLCommandBuffer>)self];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    return (id<MTLComputeCommandEncoder>)[[VMIAMetalComputeEncoder alloc] initWithCommandBuffer:(id<MTLCommandBuffer>)self];
}
@end

@implementation VMIAMetalCommandQueue
- (id<MTLDevice>)device { return (id<MTLDevice>)_vmiaDevice; }
- (id<MTLCommandBuffer>)commandBuffer {
    VMIAMetalCommandBuffer *cb = [[VMIAMetalCommandBuffer alloc] initWithQueue:(id<MTLCommandQueue>)self retainedReferences:YES];
    cb->_vmiaQueue = self;
    return (id<MTLCommandBuffer>)cb;
}
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences {
    VMIAMetalCommandBuffer *cb = [[VMIAMetalCommandBuffer alloc] initWithQueue:(id<MTLCommandQueue>)self retainedReferences:NO];
    cb->_vmiaQueue = self;
    return (id<MTLCommandBuffer>)cb;
}
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)d {
    (void)d;
    return [self commandBuffer];
}
@end

@implementation VMIAMetalDevice

+ (void)load {
    Protocol *spi = objc_getProtocol("MTLDeviceSPI");
    if (spi) class_addProtocol(self, spi);
}

- (instancetype)initWithAcceleratorPort:(io_service_t)port {
    self = [super init];
    if (!self) return nil;
    _acceleratorPort = port;
    _connect = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(port, mach_task_self(), 0, &_connect);
    if (kr != KERN_SUCCESS || !_connect) {
        return nil;
    }
    size_t capsSize = sizeof(_caps);
    kr = IOConnectCallStructMethod(_connect, VMIA_GPU_OP_GET_CAPS, NULL, 0, &_caps, &capsSize);
    if (kr != KERN_SUCCESS || _caps.protocol_version != VMIA_GPU_PROTOCOL_VERSION) {
        IOServiceClose(_connect);
        _connect = IO_OBJECT_NULL;
        return nil;
    }
    _caps.name[sizeof(_caps.name) - 1] = '\0';
    _name = [NSString stringWithUTF8String:_caps.name];
    return self;
}

- (instancetype)initWithAcceleratorPort:(io_service_t)port options:(uint64_t)options {
    (void)options;
    return [self initWithAcceleratorPort:port];
}

- (instancetype)initWithAcceleratorPort:(io_service_t)port simultaneousInstances:(unsigned long)count {
    (void)count;
    return [self initWithAcceleratorPort:port];
}

- (void)dealloc {
    if (_connect) IOServiceClose(_connect);
}

- (void)destroyHandle:(uint32_t)handle {
    if (!_connect || !handle) return;
    uint64_t s = handle;
    IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_DESTROY_OBJECT, &s, 1, NULL, NULL);
}

- (uint64_t)submitEmptyCommandBuffer {
    if (!_connect) return 0;
    uint64_t fence = 0;
    uint32_t outCount = 1;
    IOConnectCallMethod(_connect, VMIA_GPU_OP_SUBMIT, NULL, 0, NULL, 0, &fence, &outCount, NULL, NULL);
    return fence;
}

- (void)waitFence:(uint64_t)fence {
    if (!_connect || !fence) return;
    IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_WAIT_FENCE, &fence, 1, NULL, NULL);
}

- (void)_setAcceleratorService:(id)service { _acceleratorService = service; }
- (id)_acceleratorService { return _acceleratorService; }
- (io_service_t)acceleratorPort { return _acceleratorPort; }
- (unsigned long long)featureProfile { return 8; }
- (NSString *)name { return _name ?: @"VMIA Virtual GPU"; }
- (uint64_t)registryID { return _caps.registry_id; }
- (BOOL)hasUnifiedMemory { return (_caps.flags & 2u) != 0; }
- (BOOL)isLowPower { return YES; }
- (BOOL)isHeadless { return NO; }
- (BOOL)isRemovable { return NO; }
- (uint64_t)recommendedMaxWorkingSetSize { return _caps.recommended_max_working_set_size; }
- (NSUInteger)maxBufferLength { return (NSUInteger)_caps.max_buffer_length; }
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(_caps.max_threads_per_threadgroup, 1, 1); }
- (BOOL)supportsFamily:(MTLGPUFamily)family {
    return family == MTLGPUFamilyCommon1 || family == MTLGPUFamilyCommon2 || family == MTLGPUFamilyCommon3 ||
           family == MTLGPUFamilyMac2 || family == MTLGPUFamilyApple7;
}
- (BOOL)supportsFeatureSet:(MTLFeatureSet)fs { (void)fs; return YES; }

- (id<MTLCommandQueue>)newCommandQueue {
    MTLCommandQueueDescriptor *desc = [MTLCommandQueueDescriptor new];
    return [self newCommandQueueWithDescriptor:desc];
}
- (id<MTLCommandQueue>)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count {
    MTLCommandQueueDescriptor *desc = [MTLCommandQueueDescriptor new];
    desc.maxCommandBufferCount = count;
    return [self newCommandQueueWithDescriptor:desc];
}
- (id<MTLCommandQueue>)newCommandQueueWithDescriptor:(MTLCommandQueueDescriptor *)desc {
    VMIAMetalCommandQueue *q = [[VMIAMetalCommandQueue alloc] initWithDevice:(id<MTLDevice>)self descriptor:desc];
    q->_vmiaDevice = self;
    return (id<MTLCommandQueue>)q;
}

- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    if (!length) return nil;
    uint64_t inS[2] = {length, options};
    uint64_t handle = 0;
    uint32_t outC = 1;
    if (IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_CREATE_BUFFER, inS, 2, &handle, &outC) != KERN_SUCCESS || !handle)
        return nil;
    void *mem = calloc(1, length);
    if (!mem) {
        [self destroyHandle:(uint32_t)handle];
        return nil;
    }
    VMIAMetalBuffer *buf = [VMIAMetalBuffer new];
    buf->_device = self;
    buf->_handle = (uint32_t)handle;
    buf->_bytes = mem;
    buf->_length = length;
    buf->_options = options;
    buf->_ownsBytes = YES;
    return (id<MTLBuffer>)buf;
}

- (id<MTLBuffer>)newBufferWithBytes:(const void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options {
    id<MTLBuffer> buf = [self newBufferWithLength:length options:options];
    if (buf && pointer) memcpy([buf contents], pointer, length);
    return buf;
}

- (id<MTLBuffer>)newBufferWithBytesNoCopy:(void *)pointer length:(NSUInteger)length options:(MTLResourceOptions)options deallocator:(void (^)(void *, NSUInteger))deallocator {
    (void)deallocator;
    uint64_t inS[2] = {length, options};
    uint64_t handle = 0;
    uint32_t outC = 1;
    if (IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_CREATE_BUFFER, inS, 2, &handle, &outC) != KERN_SUCCESS || !handle)
        return nil;
    VMIAMetalBuffer *buf = [VMIAMetalBuffer new];
    buf->_device = self;
    buf->_handle = (uint32_t)handle;
    buf->_bytes = pointer;
    buf->_length = length;
    buf->_options = options;
    buf->_ownsBytes = NO;
    return (id<MTLBuffer>)buf;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    if (!desc) return nil;
    uint64_t handle = 0;
    uint32_t outC = 1;
    if (IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_CREATE_TEXTURE, NULL, 0, &handle, &outC) != KERN_SUCCESS || !handle)
        return nil;
    VMIAMetalTexture *tex = [VMIAMetalTexture new];
    tex->_device = self;
    tex->_handle = (uint32_t)handle;
    tex->_desc = [desc copy];
    tex->_bytesPerRow = desc.width * 4;
    tex->_pixels = calloc(desc.height ? desc.height : 1, tex->_bytesPerRow ? tex->_bytesPerRow : 4);
    return (id<MTLTexture>)tex;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc iosurface:(IOSurfaceRef)iosurface plane:(NSUInteger)plane {
    if (!desc || !iosurface) return nil;
    uint64_t handle = 0;
    uint32_t outC = 1;
    if (IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_CREATE_TEXTURE, NULL, 0, &handle, &outC) != KERN_SUCCESS || !handle)
        return nil;
    VMIAMetalTexture *tex = [VMIAMetalTexture new];
    tex->_device = self;
    tex->_handle = (uint32_t)handle;
    tex->_desc = [desc copy];
    tex->_surface = (IOSurfaceRef)CFRetain(iosurface);
    tex->_plane = plane;
    tex->_bytesPerRow = IOSurfaceGetBytesPerRowOfPlane(iosurface, plane);
    return (id<MTLTexture>)tex;
}

- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor {
    return (id<MTLSamplerState>)[[VMIAMetalSamplerState alloc] initWithDevice:(id<MTLDevice>)self samplerDescriptor:descriptor];
}

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)descriptor {
    return (id<MTLDepthStencilState>)[[VMIAMetalDepthStencilState alloc] initWithDevice:(id<MTLDevice>)self depthStencilDescriptor:descriptor];
}

- (void)doesNotRecognizeSelector:(SEL)aSelector {
    fprintf(stderr, "[VMIAMetal] UNIMPLEMENTED selector on %s: %s\n",
            NSStringFromClass([self class]).UTF8String, sel_getName(aSelector));
    fflush(stderr);
    [super doesNotRecognizeSelector:aSelector];
}

@end
#pragma clang diagnostic pop
