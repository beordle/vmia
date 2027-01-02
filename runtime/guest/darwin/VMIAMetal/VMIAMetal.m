#import <Foundation/Foundation.h>
#if TARGET_OS_SIMULATOR
#import <IOSurface/IOSurfaceRef.h>
#include "../sim_screen.h"
#include <dlfcn.h>
extern kern_return_t IORegistryEntryGetRegistryEntryID(io_object_t, uint64_t *);
extern kern_return_t IOConnectCallScalarMethod(io_connect_t, uint32_t, const uint64_t *, uint32_t, uint64_t *, uint32_t *);
extern kern_return_t IOConnectCallStructMethod(io_connect_t, uint32_t, const void *, size_t, void *, size_t *);
#else
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#endif
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "core/gpu/gpu.h"

// Metal 4's MTLTextureViewDescriptor and MTLTextureSparseTier are in the macOS 26 SDK (Xcode 26) and
// later; the macos-xcode job of ci.yml builds with Xcode 16.4, whose macOS SDK is 15.5. The iOS
// Simulator's SDK leaves them out as before (TARGET_OS_SIMULATOR).
#if !TARGET_OS_SIMULATOR && defined(__MAC_OS_X_VERSION_MAX_ALLOWED) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 260000
#define VMIA_METAL4_SDK 1
#else
#define VMIA_METAL4_SDK 0
#endif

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
- (void)addCompletedHandler:(MTLCommandBufferHandler)block;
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

@interface _MTLRenderPipelineState : NSObject
@end

@interface _MTLComputePipelineState : NSObject
@end

@class VMIAMetalDevice;
@class VMIAMetalCommandBuffer;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wprotocol"
#pragma clang diagnostic ignored "-Wobjc-protocol-property-synthesis"
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

@interface VMIAMetalResource : _MTLObjectWithLabel <MTLResource> {
    @public
    __weak VMIAMetalDevice *_device;
    uint32_t _handle;
    MTLResourceOptions _options;
    int _responsibleProcess;
}
@end

@interface VMIAMetalBuffer : VMIAMetalResource <MTLBuffer> {
    @public
    void *_bytes;
    NSUInteger _length;
    BOOL _ownsBytes;
    BOOL _isMmap;
    size_t _mappedSize;
    void (^_deallocator)(void *, NSUInteger);
}
@end

@interface VMIAMetalTexture : VMIAMetalResource <MTLTexture> {
    @public
    MTLTextureDescriptor *_desc;
    IOSurfaceRef _surface;
    NSUInteger _plane;
    void *_pixels;
    NSUInteger _bytesPerRow;
    NSUInteger _pixelsSize;
    VMIAMetalTexture *_parentTexture;
    NSUInteger _parentRelativeLevel;
    NSUInteger _parentRelativeSlice;
    VMIAMetalBuffer *_buffer;
    NSUInteger _bufferOffset;
    void *_noCopyPtr;
    NSUInteger _noCopyLen;
    void (^_noCopyDealloc)(void *, NSUInteger);
}
@end

@interface VMIAMetalLibrary : _MTLObjectWithLabel <MTLLibrary> {
    @public
    __weak VMIAMetalDevice *_device;
    uint32_t _handle;
    NSData *_mtlbData;
}
@end

@interface VMIAMetalFunction : _MTLObjectWithLabel <MTLFunction> {
    @public
    VMIAMetalLibrary *_library;
    NSString *_fnName;
    uint32_t _handle;
    MTLFunctionType _funcType;
    uint8_t _bitCodeHash[32];
    NSArray<MTLArgument *> *_cachedArgs;
    id _cachedReturnType;
    BOOL _reflQueried;
}
@end

@interface VMIAMetalArgumentEncoder : _MTLObjectWithLabel <MTLArgumentEncoder> {
    @public
    __weak VMIAMetalDevice *_device;
    VmiaGpuArgBufLayout _layout;
    VMIAMetalBuffer *_argBuf;
    NSUInteger _argOffset;
}
@end

@interface VMIAMetalRenderPipelineState : _MTLRenderPipelineState <MTLRenderPipelineState> {
    @public
    __weak VMIAMetalDevice *_device;
    uint32_t _handle;
    NSUInteger _maxTotalThreadsPerThreadgroup;
    NSUInteger _imageblockSampleLength;
}
@end

@interface VMIAMetalComputePipelineState : _MTLComputePipelineState <MTLComputePipelineState> {
    @public
    __weak VMIAMetalDevice *_device;
    uint32_t _handle;
    NSUInteger _maxTotalThreadsPerThreadgroup;
    NSUInteger _threadExecutionWidth;
    NSUInteger _staticThreadgroupMemoryLength;
}
@end

@interface VMIAMetalSamplerState : _MTLSamplerState <MTLSamplerState> {
    @public
    __weak VMIAMetalDevice *_device;
    uint32_t _handle;
}
@end

@interface VMIAMetalDepthStencilState : _MTLDepthStencilState <MTLDepthStencilState> {
    @public
    __weak VMIAMetalDevice *_device;
    uint32_t _handle;
}
@end

@interface VMIAMetalHeap : _MTLObjectWithLabel <MTLHeap> {
    @public
    __weak VMIAMetalDevice *_device;
    NSUInteger _size;
    MTLStorageMode _storageMode;
    MTLCPUCacheMode _cpuCacheMode;
    MTLHazardTrackingMode _hazardTrackingMode;
    MTLResourceOptions _resourceOptions;
    MTLHeapType _type;
}
@end

@interface VMIAMetalFence : _MTLObjectWithLabel <MTLFence> {
    @public
    __weak VMIAMetalDevice *_device;
    uint32_t _handle;
}
@end

@interface VMIAMetalEvent : _MTLObjectWithLabel <MTLEvent> {
    @public
    __weak VMIAMetalDevice *_device;
    uint32_t _handle;
}
@end

@interface VMIAMetalSharedEvent : _MTLObjectWithLabel <MTLSharedEvent> {
    @public
    __weak VMIAMetalDevice *_device;
    uint32_t _handle;
    uint64_t _signaledValue;
}
@end

@interface VMIAMetalFunctionHandle : _MTLObjectWithLabel <MTLFunctionHandle> {
    @public
    __weak VMIAMetalDevice *_device;
    uint32_t _handle;
    MTLFunctionType _funcType;
    NSString *_fnName;
}
@end

@interface VMIAMetalVisibleFunctionTable : VMIAMetalResource <MTLVisibleFunctionTable>
@end

@interface VMIAMetalIndirectRenderCommand : NSObject <MTLIndirectRenderCommand> {
    @public
    id<MTLRenderPipelineState> _pso;
    id<MTLBuffer> _vbufs[16];
    NSUInteger _voffs[16];
    uint16_t _vbufMask;
    id<MTLBuffer> _fbufs[16];
    NSUInteger _foffs[16];
    uint16_t _fbufMask;
    uint8_t _drawKind; // 0=none, 1=drawPrimitives, 2=drawIndexed
    MTLPrimitiveType _primType;
    NSUInteger _vertexStart, _vertexCount, _instanceCount, _baseInstance;
    NSInteger _baseVertex;
    NSUInteger _indexCount, _indexBufferOffset;
    MTLIndexType _indexType;
    id<MTLBuffer> _indexBuffer;
}
- (void)copyFrom:(VMIAMetalIndirectRenderCommand *)other;
@end

@interface VMIAMetalIndirectComputeCommand : NSObject <MTLIndirectComputeCommand> {
    @public
    id<MTLComputePipelineState> _pso;
    id<MTLBuffer> _bufs[16];
    NSUInteger _offs[16];
    uint16_t _bufMask;
    NSUInteger _tgMem[8];
    uint8_t _tgMemMask;
    uint8_t _dispatchKind; // 0=none, 1=threadgroups, 2=threads
    MTLSize _grid, _tptg;
    BOOL _hasBarrier;
}
- (void)copyFrom:(VMIAMetalIndirectComputeCommand *)other;
@end

@interface VMIAMetalIndirectCommandBuffer : VMIAMetalResource <MTLIndirectCommandBuffer> {
    @public
    NSUInteger _size;
    MTLIndirectCommandType _commandTypes;
    BOOL _inheritPipelineState;
    BOOL _inheritBuffers;
    NSMutableArray<VMIAMetalIndirectRenderCommand *> *_renderCmds;
    NSMutableArray<VMIAMetalIndirectComputeCommand *> *_computeCmds;
}
@end

@interface VMIAMetalCommandQueue : _MTLCommandQueue <MTLCommandQueue> {
    @public
    VMIAMetalDevice *_vmiaDevice;
}
@end

// The Simulator SDK omits this selector from MTLDrawable.
@protocol VMIADurationDrawable <MTLDrawable>
- (void)presentAfterMinimumDuration:(CFTimeInterval)duration;
@end

@interface VMIAMetalCommandBuffer : _MTLCommandBuffer <MTLCommandBuffer> {
    @public
    VMIAMetalCommandQueue *_vmiaQueue;
    uint8_t *_cmdBuf;
    size_t _cmdLen;
    size_t _cmdCap;
    NSMutableArray *_retainedObjects;
    void *_retainedSeen[16];
    uint64_t _fence;
    MTLCommandBufferStatus _vmiaStatus;
    BOOL _hasCompletedHandlers;
    uint32_t _vmiaCompletedFired;
}
- (void)appendCmd:(const void *)bytes length:(size_t)len;
- (void)retainResource:(id)obj;
@end

@interface VMIAMetalRenderEncoder : _MTLCommandEncoder <MTLRenderCommandEncoder> {
    @public
    VMIAMetalCommandBuffer *_cb;
    NSMutableData *_subStream; // non-nil when created by VMIAMetalParallelRenderEncoder
}
@end

@interface VMIAMetalParallelRenderEncoder : _MTLCommandEncoder <MTLParallelRenderCommandEncoder> {
    @public
    VMIAMetalCommandBuffer *_cb;
    NSMutableArray<VMIAMetalRenderEncoder *> *_subEncoders;
}
@end

@interface VMIAMetalBlitEncoder : _MTLCommandEncoder <MTLBlitCommandEncoder> {
    @public
    VMIAMetalCommandBuffer *_cb;
}
@end

@interface VMIAMetalComputeEncoder : _MTLCommandEncoder <MTLComputeCommandEncoder> {
    @public
    VMIAMetalCommandBuffer *_cb;
}
@end

@interface VMIAMetalDevice : _MTLDevice <MTLDevice> {
    @public
    io_service_t _acceleratorPort;
    io_connect_t _connect;
    id _acceleratorService;
    VmiaGpuCaps _caps;
    NSString *_name;
    dispatch_queue_t _completionQueue;
}
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
- (instancetype)initWithAcceleratorPort:(io_service_t)port options:(uint64_t)options;
- (instancetype)initWithAcceleratorPort:(io_service_t)port simultaneousInstances:(unsigned long)count;
- (void)destroyHandle:(uint32_t)handle;
- (kern_return_t)submitCommandBytes:(const void *)bytes length:(size_t)len fence:(uint64_t *)fence;
- (kern_return_t)waitFence:(uint64_t)fence;
@end

static inline size_t align_page(size_t n) {
    size_t p = (size_t)getpagesize();
    if (p < 16384) p = 16384;
    return (n + p - 1) & ~(p - 1);
}

static inline void vmia_fill_swizzle(VmiaGpuTextureDesc *td, MTLTextureDescriptor *desc) {
    if (!td || !desc) return;
    MTLTextureSwizzleChannels sw = desc.swizzle;
    if (sw.red != MTLTextureSwizzleRed || sw.green != MTLTextureSwizzleGreen ||
        sw.blue != MTLTextureSwizzleBlue || sw.alpha != MTLTextureSwizzleAlpha) {
        td->has_swizzle = 1;
        td->swizzle[0] = (uint8_t)sw.red;
        td->swizzle[1] = (uint8_t)sw.green;
        td->swizzle[2] = (uint8_t)sw.blue;
        td->swizzle[3] = (uint8_t)sw.alpha;
    }
}

static void vmetal_report_missing(io_connect_t connect, id obj, SEL aSelector) {
    (void)connect;
    fprintf(stderr, "[VMIAMetal] MISS:%s.%s\n", NSStringFromClass([obj class]).UTF8String, sel_getName(aSelector));
    fflush(stderr);
}

#define VMIA_CATCH_MISSING(connExpr) \
- (void)doesNotRecognizeSelector:(SEL)aSelector { \
    vmetal_report_missing((connExpr), self, aSelector); \
    [super doesNotRecognizeSelector:aSelector]; \
}

@implementation VMIAMetalResource
VMIA_CATCH_MISSING(_device ? _device->_connect : 0)
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (MTLStorageMode)storageMode { return (_options >> 4) & 0xf; }
- (MTLCPUCacheMode)cpuCacheMode { return _options & 0xf; }
- (MTLHazardTrackingMode)hazardTrackingMode { return (_options >> 8) & 0x3; }
- (MTLResourceOptions)resourceOptions { return _options; }
- (MTLResourceOptions)unfilteredResourceOptions { return _options; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (id<MTLHeap>)heap { return nil; }
- (NSUInteger)heapOffset { return 0; }
- (NSUInteger)allocatedSize { return 0; }
- (void)makeAliasable {}
- (BOOL)isAliasable { return NO; }
- (int)setOwnerWithIdentity:(uint32_t)identity { (void)identity; return 0; }
// MTLResourceSPI
- (NSUInteger)protectionOptions { return 0; }
- (BOOL)isComplete { return YES; }
- (BOOL)isWriteComplete { return YES; }
- (void)waitUntilComplete {}
- (uint64_t)allocationID { return (uint64_t)_handle; }
- (BOOL)isPurgeable { return NO; }
- (BOOL)doesAliasResource:(id<MTLResource>)resource { return resource == (id)self; }
- (BOOL)doesAliasAllResources:(const id<MTLResource> *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (BOOL)doesAliasAnyResources:(const id<MTLResource> *)resources count:(NSUInteger)count { (void)resources; (void)count; return NO; }
- (int)responsibleProcess { return _responsibleProcess; }
- (void)setResponsibleProcess:(int)pid { _responsibleProcess = pid; }
@end

@implementation VMIAMetalBuffer
- (void)dealloc {
    if (_handle) [_device destroyHandle:_handle];
    if (_deallocator) {
        _deallocator(_bytes, _length);
        _deallocator = nil;
    } else if (_isMmap && _bytes && _mappedSize) {
        munmap(_bytes, _mappedSize);
    } else if (_ownsBytes && _bytes) {
        free(_bytes);
    }
}
- (void *)contents { return _bytes; }
- (NSUInteger)length { return _length; }
- (uint64_t)gpuAddress { return (uint64_t)(uintptr_t)_bytes; }
- (void)didModifyRange:(NSRange)range { (void)range; }
- (NSUInteger)allocatedSize { return _length; }
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow {
    if (!desc || !_device || !_device->_connect || !_handle) return nil;
    VmiaGpuTextureDesc td = {
        .texture_type = (uint32_t)desc.textureType,
        .pixel_format = (uint32_t)desc.pixelFormat,
        .width = (uint32_t)desc.width,
        .height = (uint32_t)desc.height,
        .depth = (uint32_t)desc.depth,
        .mipmap_level_count = (uint32_t)desc.mipmapLevelCount,
        .sample_count = (uint32_t)desc.sampleCount,
        .array_length = (uint32_t)desc.arrayLength,
        .usage = (uint32_t)desc.usage,
        .storage_mode = (uint32_t)desc.storageMode,
        .bytes_per_row = (uint32_t)bytesPerRow,
        .backing_buffer = _handle,
        .buffer_offset = offset,
    };
    vmia_fill_swizzle(&td, desc);
    uint64_t handle = 0;
    uint32_t outC = 1;
    if (IOConnectCallMethod(_device->_connect, VMIA_GPU_OP_CREATE_TEXTURE, NULL, 0, &td, sizeof(td), &handle, &outC, NULL, NULL) != KERN_SUCCESS || !handle)
        return [(id<MTLDevice>)_device newTextureWithDescriptor:desc];
    VMIAMetalTexture *tex = [VMIAMetalTexture new];
    tex->_device = _device;
    tex->_handle = (uint32_t)handle;
    tex->_desc = [desc copy];
    tex->_bytesPerRow = bytesPerRow;
    tex->_buffer = self;
    tex->_bufferOffset = offset;
    return (id<MTLTexture>)tex;
}
// MTLBufferSPI
- (id<MTLTexture>)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage {
    (void)bytesPerImage;
    return [self newTextureWithDescriptor:desc offset:offset bytesPerRow:bytesPerRow];
}
- (id<MTLTexture>)newTiledTextureWithDescriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bytesPerRow {
    return [self newTextureWithDescriptor:desc offset:offset bytesPerRow:bytesPerRow];
}
- (IOSurfaceRef)iosurface { return NULL; }
- (IOSurfaceRef)_aneIOSurface { return NULL; }
@end

@implementation VMIAMetalTexture
VMIA_CATCH_MISSING(_device ? _device->_connect : 0)
- (void)dealloc {
    if (_pixels) {
        Class bridgeCls = NSClassFromString(@"VMIACompositorBridge");
        if (bridgeCls) {
            SEL sel = NSSelectorFromString(@"forgetMetalPixels:");
            if ([bridgeCls respondsToSelector:sel]) {
                ((void (*)(id, SEL, NSUInteger))objc_msgSend)(bridgeCls, sel, (NSUInteger)(uintptr_t)_pixels);
            }
        }
    }
    if (_handle) [_device destroyHandle:_handle];
    if (_surface) CFRelease(_surface);
    if (_pixels) free(_pixels);
    if (_noCopyDealloc && _noCopyPtr) {
        _noCopyDealloc(_noCopyPtr, _noCopyLen);
        _noCopyDealloc = nil;
    }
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
- (MTLTextureUsage)usage {
    if (_desc.usage != MTLTextureUsageUnknown) return _desc.usage;
    // Per Metal spec, MTLTextureUsageUnknown (0) grants all usages supported by the format.
    // Frameworks like SpriteKit/Jet create render targets with usage=0 and pass them to
    // [CIImage imageWithMTLTexture:], which requires (tex.usage & MTLTextureUsageShaderRead).
    return MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite |
           MTLTextureUsageRenderTarget | MTLTextureUsagePixelFormatView;
}
- (MTLStorageMode)storageMode { return _desc.storageMode; }
- (IOSurfaceRef)iosurface { return _surface; }
- (NSUInteger)iosurfacePlane { return _plane; }
- (BOOL)isFramebufferOnly { return NO; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow {
    [self replaceRegion:region mipmapLevel:level slice:0 withBytes:pixelBytes bytesPerRow:bytesPerRow bytesPerImage:0];
}
static void vmia_mtl_format_block_info(MTLPixelFormat fmt, NSUInteger *outBw, NSUInteger *outBh, NSUInteger *outBb) {
    NSUInteger bw = 1, bh = 1, bb = 4;
    switch ((NSUInteger)fmt) {
    case 1: case 10: case 11: case 12: case 13: case 14: bb = 1; break;
    case 20: case 22: case 23: case 24: case 25:
    case 30: case 31: case 32: case 33: case 34:
    case 40: case 41: case 42: case 43: case 240: case 241: bb = 2; break;
    case 103: case 104: case 105:
    case 110: case 112: case 113: case 114: case 115:
    case 550: case 552: case 553: bb = 8; break;
    case 123: case 124: case 125: bb = 16; break;
    /* BC / EAC / ETC2 (4x4 blocks) */
    case 130: case 131: case 140: case 141:
    case 170: case 172: case 180: case 181: case 182: case 183: bw = 4; bh = 4; bb = 8; break;
    case 132: case 133: case 134: case 135:
    case 142: case 143: case 150: case 151: case 152: case 153:
    case 174: case 176: case 178: case 179: bw = 4; bh = 4; bb = 16; break;
    /* ASTC sRGB & LDR (16B blocks) */
    case 186: case 204: bw = 4; bh = 4; bb = 16; break;
    case 187: case 205: bw = 5; bh = 4; bb = 16; break;
    case 188: case 206: bw = 5; bh = 5; bb = 16; break;
    case 189: case 207: bw = 6; bh = 5; bb = 16; break;
    case 190: case 208: bw = 6; bh = 6; bb = 16; break;
    case 192: case 210: bw = 8; bh = 5; bb = 16; break;
    case 193: case 211: bw = 8; bh = 6; bb = 16; break;
    case 194: case 212: bw = 8; bh = 8; bb = 16; break;
    case 195: case 213: bw = 10; bh = 5; bb = 16; break;
    case 196: case 214: bw = 10; bh = 6; bb = 16; break;
    case 197: case 215: bw = 10; bh = 8; bb = 16; break;
    case 198: case 216: bw = 10; bh = 10; bb = 16; break;
    case 199: case 217: bw = 12; bh = 10; bb = 16; break;
    case 200: case 218: bw = 12; bh = 12; bb = 16; break;
    default: bb = 4; break;
    }
    if (outBw) *outBw = bw;
    if (outBh) *outBh = bh;
    if (outBb) *outBb = bb;
}

- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage {
    if (!pixelBytes) return;
    NSUInteger bw = 1, bh = 1, bb = 4;
    vmia_mtl_format_block_info(_desc.pixelFormat, &bw, &bh, &bb);
    NSUInteger bx = (region.size.width + bw - 1) / bw;
    NSUInteger by = (region.size.height + bh - 1) / bh;
    NSUInteger tightRowBytes = bx * bb;
    NSUInteger effBpr = bytesPerRow ? bytesPerRow : tightRowBytes;
    uint8_t *dst = NULL;
    NSUInteger dstBpr = _bytesPerRow;
    if (_surface) {
        IOSurfaceLock(_surface, 0, NULL);
        dst = (uint8_t *)IOSurfaceGetBaseAddressOfPlane(_surface, _plane);
        dstBpr = IOSurfaceGetBytesPerRowOfPlane(_surface, _plane);
    } else {
        dst = (uint8_t *)_pixels;
    }
    if (dst && dstBpr && effBpr && region.size.width && region.size.height && slice == 0 && level == 0) {
        NSUInteger rowBytes = tightRowBytes;
        if (rowBytes > effBpr) rowBytes = effBpr;
        NSUInteger xOff = (region.origin.x / bw) * bb;
        NSUInteger yOff = region.origin.y / bh;
        NSUInteger maxBy = (_desc.height + bh - 1) / bh;
        if (xOff < dstBpr) {
            if (xOff + rowBytes > dstBpr) rowBytes = dstBpr - xOff;
            for (NSUInteger row = 0; row < by && yOff + row < maxBy; ++row) {
                memcpy(dst + (yOff + row) * dstBpr + xOff,
                       (const uint8_t *)pixelBytes + row * effBpr, rowBytes);
            }
        }
    }
    if (_surface) IOSurfaceUnlock(_surface, 0, NULL);
    if (!_surface && _handle && _device && _device->_connect && pixelBytes && effBpr && region.size.width && region.size.height) {
        NSUInteger depth = region.size.depth ? region.size.depth : 1;
        NSUInteger effBpi = bytesPerImage ? bytesPerImage : effBpr * by;
        NSUInteger lastRowBytes = tightRowBytes;
        if (lastRowBytes > effBpr) lastRowBytes = effBpr;
        uint64_t psize = (depth > 1)
            ? ((uint64_t)(depth - 1) * (uint64_t)effBpi + (uint64_t)(by - 1) * (uint64_t)effBpr + (uint64_t)lastRowBytes)
            : ((uint64_t)(by - 1) * (uint64_t)effBpr + (uint64_t)lastRowBytes);
        VmiaGpuTexUploadDesc ud = {
            .texture = _handle,
            .x = (uint32_t)region.origin.x,
            .y = (uint32_t)region.origin.y,
            .z = (uint32_t)region.origin.z,
            .width = (uint32_t)region.size.width,
            .height = (uint32_t)region.size.height,
            .depth = (uint32_t)depth,
            .bytes_per_row = (uint32_t)effBpr,
            .bytes_per_image = (uint32_t)(depth > 1 ? effBpi : 0),
            .level = (uint32_t)level,
            .slice = (uint32_t)slice,
            .guest_pixels_addr = (uint64_t)(uintptr_t)pixelBytes,
            .pixels_size = psize,
        };
        IOConnectCallMethod(_device->_connect, VMIA_GPU_OP_UPLOAD_TEXTURE, NULL, 0, &ud, sizeof(ud), NULL, NULL, NULL, NULL);
    }
}
- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level {
    [self getBytes:pixelBytes bytesPerRow:bytesPerRow bytesPerImage:0 fromRegion:region mipmapLevel:level slice:0];
}
// MTLTextureSPI & MTLTexture remaining required methods
- (NSUInteger)allocatedSize { return _pixelsSize; }
- (id<MTLBuffer>)buffer { return (id<MTLBuffer>)_buffer; }
- (NSUInteger)bufferOffset { return _bufferOffset; }
- (NSUInteger)bufferBytesPerRow { return _bytesPerRow; }
- (id<MTLTexture>)parentTexture { return (id<MTLTexture>)_parentTexture; }
- (NSUInteger)parentRelativeLevel { return _parentRelativeLevel; }
- (NSUInteger)parentRelativeSlice { return _parentRelativeSlice; }
- (id<MTLResource>)rootResource { return _buffer ? (id<MTLResource>)_buffer : (id<MTLResource>)_parentTexture; }
- (id<MTLTexture>)remoteStorageTexture { return nil; }
- (id<MTLTexture>)newRemoteTextureViewForDevice:(id<MTLDevice>)device { (void)device; return nil; }
#if !TARGET_OS_SIMULATOR
- (MTLSharedTextureHandle *)newSharedTextureHandle { return nil; }
#endif
- (MTLTextureSwizzleChannels)swizzle { return _desc ? _desc.swizzle : MTLTextureSwizzleChannelsDefault; }
- (MTLTextureCompressionType)compressionType { return MTLTextureCompressionTypeLossless; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){(uint64_t)_handle}; }
- (BOOL)isShareable { return _surface != NULL; }
- (BOOL)allowGPUOptimizedContents { return YES; }
#if VMIA_METAL4_SDK
- (MTLTextureSparseTier)sparseTextureTier { return MTLTextureSparseTierNone; }
#elif !TARGET_OS_SIMULATOR
// The same answer for Metal 4 on macOS 26 when this SDK has no MTLTextureSparseTier: 0 is its None.
- (NSInteger)sparseTextureTier { return 0; }
#endif
- (id<MTLTexture>)createViewWithFormat:(MTLPixelFormat)pixelFormat type:(MTLTextureType)textureType levels:(NSRange)levelRange slices:(NSRange)sliceRange swizzle:(const MTLTextureSwizzleChannels *)swizzle {
    if (!_device || !_device->_connect || !_handle) return (id<MTLTexture>)self;
    NSUInteger vw = (_desc.width >> levelRange.location) ? (_desc.width >> levelRange.location) : 1;
    NSUInteger vh = (_desc.height >> levelRange.location) ? (_desc.height >> levelRange.location) : 1;
    NSUInteger vdp = (_desc.depth >> levelRange.location) ? (_desc.depth >> levelRange.location) : 1;
    VmiaGpuTextureDesc td = {
        .texture_type = (uint32_t)textureType,
        .pixel_format = (uint32_t)pixelFormat,
        .width = (uint32_t)vw,
        .height = (uint32_t)vh,
        .depth = (uint32_t)vdp,
        .parent_texture = _handle,
        .base_level = (uint32_t)levelRange.location,
        .level_count = (uint32_t)levelRange.length,
        .base_slice = (uint32_t)sliceRange.location,
        .slice_count = (uint32_t)sliceRange.length,
    };
    if (swizzle) {
        td.has_swizzle = 1;
        td.swizzle[0] = (uint8_t)swizzle->red;
        td.swizzle[1] = (uint8_t)swizzle->green;
        td.swizzle[2] = (uint8_t)swizzle->blue;
        td.swizzle[3] = (uint8_t)swizzle->alpha;
    }
    uint64_t handle = 0;
    uint32_t outC = 1;
    if (IOConnectCallMethod(_device->_connect, VMIA_GPU_OP_CREATE_TEXTURE, NULL, 0, &td, sizeof(td), &handle, &outC, NULL, NULL) != KERN_SUCCESS || !handle)
        return (id<MTLTexture>)self;
    VMIAMetalTexture *tex = [VMIAMetalTexture new];
    tex->_device = _device;
    tex->_handle = (uint32_t)handle;
    MTLTextureDescriptor *vd = [_desc copy];
    vd.pixelFormat = pixelFormat;
    vd.textureType = textureType;
    vd.width = vw;
    vd.height = vh;
    vd.depth = vdp;
    if (levelRange.length) vd.mipmapLevelCount = levelRange.length;
    if (sliceRange.length) vd.arrayLength = sliceRange.length;
    if (swizzle) vd.swizzle = *swizzle;
    tex->_desc = vd;
    tex->_parentTexture = self;
    tex->_parentRelativeLevel = levelRange.location;
    tex->_parentRelativeSlice = sliceRange.location;
    if (_surface) tex->_surface = (IOSurfaceRef)CFRetain(_surface);
    tex->_plane = _plane;
    tex->_bytesPerRow = _bytesPerRow;
    tex->_pixelsSize = _pixelsSize;
    return (id<MTLTexture>)tex;
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat {
    return [self createViewWithFormat:pixelFormat type:_desc.textureType levels:NSMakeRange(0, _desc.mipmapLevelCount) slices:NSMakeRange(0, _desc.arrayLength) swizzle:NULL];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)textureType levels:(NSRange)levelRange slices:(NSRange)sliceRange {
    return [self createViewWithFormat:pixelFormat type:textureType levels:levelRange slices:sliceRange swizzle:NULL];
}
- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pixelFormat textureType:(MTLTextureType)textureType levels:(NSRange)levelRange slices:(NSRange)sliceRange swizzle:(MTLTextureSwizzleChannels)swizzle {
    return [self createViewWithFormat:pixelFormat type:textureType levels:levelRange slices:sliceRange swizzle:&swizzle];
}
#if VMIA_METAL4_SDK
- (id<MTLTexture>)newTextureViewWithDescriptor:(MTLTextureViewDescriptor *)desc {
    if (!desc) return (id<MTLTexture>)self;
    MTLTextureSwizzleChannels sw = desc.swizzle;
    return [self createViewWithFormat:desc.pixelFormat type:desc.textureType levels:desc.levelRange slices:desc.sliceRange swizzle:&sw];
}
#elif !TARGET_OS_SIMULATOR
// Metal 4's view of a MTLTextureViewDescriptor, which this SDK does not declare: its properties are
// read by message, so that a bundle built with an older SDK answers macOS 26's callers the same.
- (id<MTLTexture>)newTextureViewWithDescriptor:(id)desc {
    if (!desc) return (id<MTLTexture>)self;
    MTLTextureSwizzleChannels sw = ((MTLTextureSwizzleChannels (*)(id, SEL))objc_msgSend)(desc, sel_registerName("swizzle"));
    MTLPixelFormat format = ((MTLPixelFormat (*)(id, SEL))objc_msgSend)(desc, sel_registerName("pixelFormat"));
    MTLTextureType type = ((MTLTextureType (*)(id, SEL))objc_msgSend)(desc, sel_registerName("textureType"));
    NSRange levels = ((NSRange (*)(id, SEL))objc_msgSend)(desc, sel_registerName("levelRange"));
    NSRange slices = ((NSRange (*)(id, SEL))objc_msgSend)(desc, sel_registerName("sliceRange"));
    return [self createViewWithFormat:format type:type levels:levels slices:slices swizzle:&sw];
}
#endif
- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow bytesPerImage:(NSUInteger)bytesPerImage fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
    if (!pixelBytes || !region.size.width || !region.size.height) return;
    NSUInteger bw = 1, bh = 1, bb = 4;
    vmia_mtl_format_block_info(_desc.pixelFormat, &bw, &bh, &bb);
    NSUInteger bx = (region.size.width + bw - 1) / bw;
    NSUInteger by = (region.size.height + bh - 1) / bh;
    if (!_surface && _handle && _device && _device->_connect) {
        NSUInteger depth = region.size.depth ? region.size.depth : 1;
        NSUInteger effBpr = bytesPerRow ? bytesPerRow : bx * bb;
        NSUInteger effBpi = bytesPerImage ? bytesPerImage : effBpr * by;
        uint64_t psize = (depth > 1) ? ((uint64_t)effBpi * (uint64_t)depth) : ((uint64_t)effBpr * (uint64_t)by);
        VmiaGpuTexUploadDesc ud = {
            .texture = _handle,
            .x = (uint32_t)region.origin.x,
            .y = (uint32_t)region.origin.y,
            .z = (uint32_t)region.origin.z,
            .width = (uint32_t)region.size.width,
            .height = (uint32_t)region.size.height,
            .depth = (uint32_t)depth,
            .bytes_per_row = (uint32_t)effBpr,
            .bytes_per_image = (uint32_t)(depth > 1 ? effBpi : 0),
            .level = (uint32_t)level,
            .slice = (uint32_t)slice,
            .guest_pixels_addr = (uint64_t)(uintptr_t)pixelBytes,
            .pixels_size = psize,
        };
        if (IOConnectCallMethod(_device->_connect, VMIA_GPU_OP_READ_TEXTURE, NULL, 0, &ud, sizeof(ud), NULL, NULL, NULL, NULL) == KERN_SUCCESS)
            return;
    }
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
        NSUInteger bpp = (_desc.width && srcBpr >= _desc.width) ? (srcBpr / _desc.width) : 4;
        if (bpp != 1 && bpp != 2 && bpp != 4 && bpp != 8 && bpp != 16) bpp = 4;
        NSUInteger xOff = region.origin.x * bpp;
        NSUInteger copyBytes = region.size.width * bpp;
        if (copyBytes > bytesPerRow) copyBytes = bytesPerRow;
        if (xOff < srcBpr) {
            if (xOff + copyBytes > srcBpr) copyBytes = srcBpr - xOff;
            for (NSUInteger row = 0; row < region.size.height && region.origin.y + row < _desc.height; ++row) {
                memcpy((uint8_t *)pixelBytes + row * bytesPerRow, src + (region.origin.y + row) * srcBpr + xOff, copyBytes);
            }
        }
    }
    if (_surface) IOSurfaceUnlock(_surface, kIOSurfaceLockReadOnly, NULL);
}
- (uint64_t)gpuHandle { return (uint64_t)_handle; }
- (NSUInteger)numFaces { return (_desc.textureType == MTLTextureTypeCube || _desc.textureType == MTLTextureTypeCubeArray) ? 6 : 1; }
- (NSUInteger)rotation { return 0; }
- (uint32_t)swizzleKey { return 0; }
- (NSInteger)compressionFeedback { return 0; }
- (BOOL)isCompressed { return NO; }
- (BOOL)isDrawable { return _surface != NULL; }
- (NSUInteger)compressionFootprint { return 0; }
- (void)didModifyData {}
- (NSUInteger)colorSpaceConversionMatrix { return 0; }
@end

@interface MTLFunctionConstantValues (VMIAInternalSPI)
- (NSArray *)newIndexedConstantArray;
- (NSArray *)newNamedConstantArray;
@end

@protocol VMIAConstItemSPI
- (NSUInteger)index;
- (NSString *)name;
- (MTLDataType)dataType;
- (const void *)data;
@end

static size_t vmia_mtl_data_type_size(MTLDataType dt) {
    switch (dt) {
    case MTLDataTypeBool:
    case MTLDataTypeChar:
    case MTLDataTypeUChar: return 1;
    case MTLDataTypeBool2:
    case MTLDataTypeChar2:
    case MTLDataTypeUChar2:
    case MTLDataTypeShort:
    case MTLDataTypeUShort:
    case MTLDataTypeHalf: return 2;
    case MTLDataTypeBool3:
    case MTLDataTypeBool4:
    case MTLDataTypeChar3:
    case MTLDataTypeChar4:
    case MTLDataTypeUChar3:
    case MTLDataTypeUChar4:
    case MTLDataTypeShort2:
    case MTLDataTypeUShort2:
    case MTLDataTypeHalf2:
    case MTLDataTypeInt:
    case MTLDataTypeUInt:
    case MTLDataTypeFloat: return 4;
    case MTLDataTypeShort3:
    case MTLDataTypeShort4:
    case MTLDataTypeUShort3:
    case MTLDataTypeUShort4:
    case MTLDataTypeHalf3:
    case MTLDataTypeHalf4:
    case MTLDataTypeInt2:
    case MTLDataTypeUInt2:
    case MTLDataTypeFloat2:
    case MTLDataTypeLong:
    case MTLDataTypeULong: return 8;
    case MTLDataTypeInt3:
    case MTLDataTypeInt4:
    case MTLDataTypeUInt3:
    case MTLDataTypeUInt4:
    case MTLDataTypeFloat3:
    case MTLDataTypeFloat4:
    case MTLDataTypeLong2:
    case MTLDataTypeULong2:
    case MTLDataTypeFloat2x2: return 16;
    case MTLDataTypeLong3:
    case MTLDataTypeLong4:
    case MTLDataTypeULong3:
    case MTLDataTypeULong4:
    case MTLDataTypeFloat2x3:
    case MTLDataTypeFloat3x2:
    case MTLDataTypeFloat2x4:
    case MTLDataTypeFloat4x2: return 32;
    case MTLDataTypeFloat3x3:
    case MTLDataTypeFloat3x4:
    case MTLDataTypeFloat4x3:
    case MTLDataTypeFloat4x4: return 64;
    default: return 16;
    }
}

@implementation VMIAMetalLibrary
VMIA_CATCH_MISSING(_device ? _device->_connect : 0)
- (void)dealloc { if (_handle) [_device destroyHandle:_handle]; }
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName {
    return [self createFunction:functionName constants:nil specializedName:nil options:0 error:nil];
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)constantValues error:(NSError **)error {
    return [self createFunction:name constants:constantValues specializedName:nil options:0 error:error];
}
- (id<MTLFunction>)createFunction:(NSString *)name constants:(MTLFunctionConstantValues *)constantValues specializedName:(NSString *)specName options:(MTLFunctionOptions)options error:(NSError **)error {
    if (!name || !_device || !_handle) return nil;
    NSArray *indexed = (constantValues && [constantValues respondsToSelector:@selector(newIndexedConstantArray)])
        ? [constantValues newIndexedConstantArray] : nil;
    NSArray *named = (constantValues && [constantValues respondsToSelector:@selector(newNamedConstantArray)])
        ? [constantValues newNamedConstantArray] : nil;
    NSUInteger count = indexed.count + named.count;
    size_t total = sizeof(VmiaGpuFunctionDesc) + count * sizeof(VmiaGpuFuncConst);
    NSMutableData *buf = [NSMutableData dataWithLength:total];
    VmiaGpuFunctionDesc *desc = (VmiaGpuFunctionDesc *)buf.mutableBytes;
    desc->library = _handle;
    desc->const_count = (uint32_t)count;
    desc->options = (uint32_t)options;
    strlcpy(desc->name, name.UTF8String, sizeof(desc->name));
    if (specName.length) strlcpy(desc->specialized_name, specName.UTF8String, sizeof(desc->specialized_name));
    VmiaGpuFuncConst *out = (VmiaGpuFuncConst *)(desc + 1);
    NSUInteger idx = 0;
    for (id<VMIAConstItemSPI> item in indexed) {
        VmiaGpuFuncConst c = {0};
        c.is_named = 0;
        c.index = (uint32_t)[item index];
        MTLDataType dt = [item dataType];
        c.data_type = (uint32_t)dt;
        size_t sz = vmia_mtl_data_type_size(dt);
        if (sz > sizeof(c.data)) sz = sizeof(c.data);
        c.data_len = (uint32_t)sz;
        const void *p = [item data];
        if (p) memcpy(c.data, p, sz);
        out[idx++] = c;
    }
    for (id<VMIAConstItemSPI> item in named) {
        VmiaGpuFuncConst c = {0};
        c.is_named = 1;
        MTLDataType dt = [item dataType];
        c.data_type = (uint32_t)dt;
        NSString *cn = [item name];
        if (cn) strlcpy(c.name, cn.UTF8String, sizeof(c.name));
        size_t sz = vmia_mtl_data_type_size(dt);
        if (sz > sizeof(c.data)) sz = sizeof(c.data);
        c.data_len = (uint32_t)sz;
        const void *p = [item data];
        if (p) memcpy(c.data, p, sz);
        out[idx++] = c;
    }
    uint64_t inS[2] = {(uint64_t)(uintptr_t)buf.bytes, total};
    uint64_t outS[2] = {0, 0};
    uint32_t outC = 2;
    if (IOConnectCallScalarMethod(_device->_connect, VMIA_GPU_OP_CREATE_FUNCTION, inS, 2, outS, &outC) != KERN_SUCCESS ||
        outS[0] == 0) {
        if (error) *error = [NSError errorWithDomain:@"VMIAMetal" code:-1 userInfo:nil];
        return nil;
    }
    VMIAMetalFunction *fn = [VMIAMetalFunction new];
    fn->_library = self;
    fn->_fnName = [name copy];
    fn->_handle = (uint32_t)outS[0];
    fn->_funcType = (outC >= 2 && outS[1] != 0) ? (MTLFunctionType)outS[1] : MTLFunctionTypeVertex;
    return (id<MTLFunction>)fn;
}
- (NSArray<NSString *> *)functionNames {
    if (!_device || !_device->_connect || !_handle) return @[];
    uint64_t inS[1] = {_handle};
    size_t outSize = 65536;
    char *buf = malloc(outSize);
    if (!buf) return @[];
    NSMutableArray<NSString *> *res = [NSMutableArray array];
    if (IOConnectCallMethod(_device->_connect, VMIA_GPU_OP_GET_LIBRARY_FUNCTIONS,
                            inS, 1, NULL, 0, NULL, NULL, buf, &outSize) == KERN_SUCCESS && outSize > 0) {
        size_t pos = 0;
        while (pos < outSize) {
            size_t len = strnlen(buf + pos, outSize - pos);
            if (len > 0) {
                NSString *s = [[NSString alloc] initWithBytes:buf + pos length:len encoding:NSUTF8StringEncoding];
                if (s) [res addObject:s];
            }
            pos += len + 1;
        }
    }
    free(buf);
    return res;
}
// MTLLibrarySPI
- (NSData *)bitcodeData { return _mtlbData; }
- (id<MTLFunction>)newExternFunctionWithName:(NSString *)name { return [self newFunctionWithName:name]; }
- (void)setShaderValidationEnabled:(BOOL)enabled { (void)enabled; }
- (BOOL)shaderValidationEnabled { return NO; }
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)cv functionCache:(id)cache error:(NSError **)error {
    (void)cache;
    return [self newFunctionWithName:name constantValues:cv error:error];
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)cv pipelineLibrary:(id)pl error:(NSError **)error {
    (void)pl;
    return [self newFunctionWithName:name constantValues:cv error:error];
}
- (void)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)cv pipelineLibrary:(id)pl completionHandler:(void (^)(id<MTLFunction>, NSError *))handler {
    (void)pl;
    NSError *err = nil;
    id<MTLFunction> fn = [self newFunctionWithName:name constantValues:cv error:&err];
    if (handler) handler(fn, err);
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)desc destinationArchive:(id)archive error:(NSError **)error {
    (void)archive;
    return [self createFunction:desc.name constants:desc.constantValues specializedName:desc.specializedName options:desc.options error:error];
}
- (id<MTLFunction>)newFunctionWithDescriptor:(MTLFunctionDescriptor *)desc error:(NSError **)error {
    return [self createFunction:desc.name constants:desc.constantValues specializedName:desc.specializedName options:desc.options error:error];
}
- (void)newFunctionWithDescriptor:(MTLFunctionDescriptor *)desc completionHandler:(void (^)(id<MTLFunction>, NSError *))handler {
    NSError *err = nil;
    id<MTLFunction> fn = [self createFunction:desc.name constants:desc.constantValues specializedName:desc.specializedName options:desc.options error:&err];
    if (handler) handler(fn, err);
}
- (void)newFunctionWithName:(NSString *)name constantValues:(MTLFunctionConstantValues *)cv completionHandler:(void (^)(id<MTLFunction>, NSError *))handler {
    NSError *err = nil;
    id<MTLFunction> fn = [self newFunctionWithName:name constantValues:cv error:&err];
    if (handler) handler(fn, err);
}
- (id<MTLFunction>)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)desc error:(NSError **)error {
    return [self newFunctionWithName:desc.name constantValues:desc.constantValues error:error];
}
- (void)newIntersectionFunctionWithDescriptor:(MTLIntersectionFunctionDescriptor *)desc completionHandler:(void (^)(id<MTLFunction>, NSError *))handler {
    NSError *err = nil;
    id<MTLFunction> fn = [self newFunctionWithName:desc.name constantValues:desc.constantValues error:&err];
    if (handler) handler(fn, err);
}
- (MTLLibraryType)type { return MTLLibraryTypeExecutable; }
- (NSString *)installName { return nil; }
- (NSString *)overrideTriple { return nil; }
- (void)setOverrideTriple:(NSString *)triple { (void)triple; }
- (NSArray<NSString *> *)externFunctionNames { return @[]; }
- (NSUUID *)libraryIdentifier { return [NSUUID UUID]; }
- (BOOL)serializeToURL:(NSURL *)url error:(NSError **)error {
    if (!_mtlbData || !url) return NO;
    return [_mtlbData writeToURL:url options:NSDataWritingAtomic error:error];
}
@end

@implementation VMIAMetalFunction
VMIA_CATCH_MISSING((_library && _library->_device) ? _library->_device->_connect : 0)
- (void)dealloc { if (_handle && _library && _library->_device) [_library->_device destroyHandle:_handle]; }
- (id<MTLDevice>)device { return (id<MTLDevice>)_library->_device; }
- (NSString *)name { return _fnName; }
- (MTLFunctionType)functionType {
    if (_funcType) return _funcType;
    if (_library && _library->_device && _library->_handle && _fnName) {
        const char *utf8 = [_fnName UTF8String];
        if (utf8 && *utf8) {
            uint64_t inS[1] = {_library->_handle};
            uint64_t outS[1] = {0};
            uint32_t outC = 1;
            if (IOConnectCallMethod(_library->_device->_connect, VMIA_GPU_OP_GET_FUNCTION_TYPE,
                                    inS, 1, utf8, strlen(utf8) + 1,
                                    outS, &outC, NULL, NULL) == KERN_SUCCESS &&
                outC >= 1 && outS[0] != 0) {
                return (MTLFunctionType)outS[0];
            }
        }
    }
    if ([_fnName hasPrefix:@"fs"] || [_fnName containsString:@"frag"]) return MTLFunctionTypeFragment;
    if ([_fnName hasPrefix:@"cs"] || [_fnName containsString:@"kern"] || [_fnName containsString:@"comp"]) return MTLFunctionTypeKernel;
    return MTLFunctionTypeVertex;
}
- (NSArray<MTLAttribute *> *)stageInputAttributes { return @[]; }
- (NSArray<MTLVertexAttribute *> *)vertexAttributes { return @[]; }
- (MTLFunctionOptions)options { return 0; }
- (MTLPatchType)patchType { return MTLPatchTypeNone; }
- (NSInteger)patchControlPointCount { return -1; }
- (NSDictionary<NSString *, MTLFunctionConstant *> *)functionConstantsDictionary { return @{}; }
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)idx {
    if (!_library || !_library->_device || !_handle) return nil;
    uint64_t inS[2] = {_handle, (uint64_t)idx};
    VmiaGpuArgBufLayout lay;
    memset(&lay, 0, sizeof(lay));
    size_t outSz = sizeof(lay);
    if (IOConnectCallMethod(_library->_device->_connect, VMIA_GPU_OP_GET_ARGBUF_LAYOUT,
                            inS, 2, NULL, 0, NULL, NULL, &lay, &outSz) != KERN_SUCCESS ||
        outSz < sizeof(lay) || lay.encoded_length == 0u) {
        return nil;
    }
    VMIAMetalArgumentEncoder *enc = [VMIAMetalArgumentEncoder new];
    enc->_device = _library->_device;
    enc->_layout = lay;
    return enc;
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)idx reflection:(MTLAutoreleasedArgument *)refl {
    if (refl) *refl = nil;
    return [self newArgumentEncoderWithBufferIndex:idx];
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)idx pipelineLibrary:(id)pl {
    (void)pl;
    return [self newArgumentEncoderWithBufferIndex:idx];
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)idx reflection:(MTLAutoreleasedArgument *)refl pipelineLibrary:(id)pl {
    (void)pl;
    if (refl) *refl = nil;
    return [self newArgumentEncoderWithBufferIndex:idx];
}
- (id<MTLArgumentEncoder>)newArgumentEncoderWithBufferIndex:(NSUInteger)idx reflection:(MTLAutoreleasedArgument *)refl binaryArchives:(NSArray *)ba {
    (void)ba;
    if (refl) *refl = nil;
    return [self newArgumentEncoderWithBufferIndex:idx];
}
- (NSData *)bitcodeData { return _library ? _library->_mtlbData : nil; }
- (const void *)bitCodeHash {
    uint64_t h1 = 14695981039346656037ULL ^ (uint64_t)_handle ^ ((uint64_t)(_library ? _library->_handle : 0) << 32);
    const char *s = _fnName ? _fnName.UTF8String : "";
    for (; *s; ++s) { h1 ^= (uint8_t)*s; h1 *= 1099511628211ULL; }
    uint64_t h2 = h1 ^ 0x9e3779b97f4a7c15ULL;
    memcpy(_bitCodeHash, &h1, 8);
    memcpy(_bitCodeHash + 8, &h2, 8);
    memcpy(_bitCodeHash + 16, &h1, 8);
    memcpy(_bitCodeHash + 24, &h2, 8);
    return _bitCodeHash;
}
static NSArray<MTLArgument *> *vmia_query_func_reflection_ex(io_connect_t connect, id<MTLFunction> fnObj, MTLDataType *outRetType);
- (void)ensureReflection {
    if (_reflQueried) return;
    _reflQueried = YES;
    if (_library && _library->_device && _handle) {
        MTLDataType rt = MTLDataTypeNone;
        _cachedArgs = vmia_query_func_reflection_ex(_library->_device->_connect, self, &rt);
        if (rt != MTLDataTypeNone) {
            Class tc = objc_getClass("VMIAMetalType");
            if (tc) {
                id obj = [tc new];
                [obj setValue:@(rt) forKey:@"dataType"];
                _cachedReturnType = obj;
            }
        }
    }
}
- (id)returnType { [self ensureReflection]; return _cachedReturnType; }
- (NSString *)filePath { return nil; }
- (NSString *)unpackedFilePath { return nil; }
- (NSInteger)lineNumber { return 0; }
- (id)functionHandle { return nil; }
- (NSArray *)importedLibraries { return @[]; }
- (NSArray *)importedSymbols { return @[]; }
- (NSArray *)bindings { [self ensureReflection]; return _cachedArgs ?: @[]; }
- (NSArray *)arguments { [self ensureReflection]; return _cachedArgs ?: @[]; }
- (id)debugInstrumentationData { return nil; }
- (NSArray *)relocations { return @[]; }
- (void)setRelocations:(NSArray *)r { (void)r; }
- (NSUInteger)renderTargetArrayIndexType { return 0; }
- (id)reflectionWithOptions:(NSUInteger)opts { (void)opts; return nil; }
- (id)reflectionWithOptions:(NSUInteger)opts pipelineLibrary:(id)pl { (void)opts; (void)pl; return nil; }
- (id)reflectionWithOptions:(NSUInteger)opts binaryArchives:(NSArray *)ba { (void)opts; (void)ba; return nil; }
- (void)reflectionWithOptions:(NSUInteger)opts completionHandler:(void (^)(id))handler { (void)opts; if (handler) handler(nil); }
@end

@implementation VMIAMetalArgumentEncoder
VMIA_CATCH_MISSING(_device ? _device->_connect : 0)
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSUInteger)encodedLength { return _layout.encoded_length ? _layout.encoded_length : 16; }
- (NSUInteger)alignment { return _layout.alignment ? _layout.alignment : 16; }
- (void)setArgumentBuffer:(id<MTLBuffer>)argumentBuffer offset:(NSUInteger)offset {
    _argBuf = (VMIAMetalBuffer *)argumentBuffer;
    _argOffset = offset;
}
- (void)setArgumentBuffer:(id<MTLBuffer>)argumentBuffer startOffset:(NSUInteger)startOffset arrayElement:(NSUInteger)arrayElement {
    _argBuf = (VMIAMetalBuffer *)argumentBuffer;
    _argOffset = startOffset + arrayElement * [self encodedLength];
}
- (const VmiaGpuArgBufField *)_findField:(NSUInteger)index {
    for (uint32_t i = 0; i < _layout.field_count; ++i) {
        if (_layout.fields[i].field_id == (uint32_t)index) return &_layout.fields[i];
    }
    return NULL;
}
- (void)setBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    const VmiaGpuArgBufField *f = [self _findField:index];
    if (!f || !_argBuf || !_argBuf->_bytes) return;
    NSUInteger pos = _argOffset + f->byte_offset;
    if (pos + 8 > _argBuf->_length) return;
    uint32_t h = buffer ? ((VMIAMetalBuffer *)buffer)->_handle : 0u;
    uint64_t rec = (uint64_t)h | ((uint64_t)(offset & 0xFFFFFFFFu) << 32);
    memcpy((uint8_t *)_argBuf->_bytes + pos, &rec, sizeof(rec));
}
- (void)setBuffers:(const id<MTLBuffer> __nullable [__nonnull])buffers offsets:(const NSUInteger [__nonnull])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
    }
}
- (void)setTexture:(id<MTLTexture>)texture atIndex:(NSUInteger)index {
    const VmiaGpuArgBufField *f = [self _findField:index];
    if (!f || !_argBuf || !_argBuf->_bytes) return;
    NSUInteger pos = _argOffset + f->byte_offset;
    if (pos + 8 > _argBuf->_length) return;
    uint32_t h = texture ? ((VMIAMetalTexture *)texture)->_handle : 0u;
    uint64_t rec = (uint64_t)h;
    memcpy((uint8_t *)_argBuf->_bytes + pos, &rec, sizeof(rec));
}
- (void)setTextures:(const id<MTLTexture> __nullable [__nonnull])textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setTexture:textures[i] atIndex:range.location + i];
    }
}
- (void)setSamplerState:(id<MTLSamplerState>)sampler atIndex:(NSUInteger)index {
    const VmiaGpuArgBufField *f = [self _findField:index];
    if (!f || !_argBuf || !_argBuf->_bytes) return;
    NSUInteger pos = _argOffset + f->byte_offset;
    if (pos + 8 > _argBuf->_length) return;
    uint32_t h = sampler ? ((VMIAMetalSamplerState *)sampler)->_handle : 0u;
    uint64_t rec = (uint64_t)h;
    memcpy((uint8_t *)_argBuf->_bytes + pos, &rec, sizeof(rec));
}
- (void)setSamplerStates:(const id<MTLSamplerState> __nullable [__nonnull])samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setSamplerState:samplers[i] atIndex:range.location + i];
    }
}
- (void *)constantDataAtIndex:(NSUInteger)index {
    const VmiaGpuArgBufField *f = [self _findField:index];
    if (!f || !_argBuf || !_argBuf->_bytes) return NULL;
    NSUInteger pos = _argOffset + f->byte_offset;
    if (pos + f->byte_size > _argBuf->_length) return NULL;
    return (uint8_t *)_argBuf->_bytes + pos;
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pipeline atIndex:(NSUInteger)index { (void)pipeline; (void)index; }
- (void)setRenderPipelineStates:(const id<MTLRenderPipelineState> __nullable [__nonnull])pipelines withRange:(NSRange)range { (void)pipelines; (void)range; }
- (void)setComputePipelineState:(id<MTLComputePipelineState>)pipeline atIndex:(NSUInteger)index { (void)pipeline; (void)index; }
- (void)setComputePipelineStates:(const id<MTLComputePipelineState> __nullable [__nonnull])pipelines withRange:(NSRange)range { (void)pipelines; (void)range; }
- (void)setIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)icb atIndex:(NSUInteger)index { (void)icb; (void)index; }
- (void)setIndirectCommandBuffers:(const id<MTLIndirectCommandBuffer> __nullable [__nonnull])icbs withRange:(NSRange)range { (void)icbs; (void)range; }
- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)as atIndex:(NSUInteger)index { (void)as; (void)index; }
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)vft atBufferIndex:(NSUInteger)index { (void)vft; (void)index; }
- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> __nullable [__nonnull])vfts withBufferRange:(NSRange)range { (void)vfts; (void)range; }
- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)ift atBufferIndex:(NSUInteger)index { (void)ift; (void)index; }
- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> __nullable [__nonnull])ifts withBufferRange:(NSRange)range { (void)ifts; (void)range; }
- (id<MTLArgumentEncoder>)newArgumentEncoderForBufferAtIndex:(NSUInteger)index { (void)index; return nil; }
@end

@implementation VMIAMetalRenderPipelineState
VMIA_CATCH_MISSING(_device ? _device->_connect : 0)
- (void)dealloc { if (_handle) [_device destroyHandle:_handle]; }
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _maxTotalThreadsPerThreadgroup ? _maxTotalThreadsPerThreadgroup : 1024; }
- (BOOL)threadgroupSizeMatchesTileSize { return YES; }
- (NSUInteger)imageblockSampleLength { return _imageblockSampleLength; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dims {
    NSUInteger sl = _imageblockSampleLength ? _imageblockSampleLength : 16;
    return dims.width * dims.height * sl;
}
- (id)newFragmentShaderDebugInfo { return nil; }
- (id)newVertexShaderDebugInfo { return nil; }
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function stage:(MTLRenderStages)stage {
    (void)stage;
    if (![function isKindOfClass:[VMIAMetalFunction class]] || !_device || !_device->_connect || !_handle) return nil;
    VMIAMetalFunction *fn = (VMIAMetalFunction *)function;
    uint64_t inS[3] = {_handle, VMIA_GPU_OBJ_RENDER_PIPELINE, fn->_handle};
    uint64_t outH = 0;
    uint32_t outC = 1;
    if (IOConnectCallScalarMethod(_device->_connect, VMIA_GPU_OP_GET_FUNC_HANDLE, inS, 3, &outH, &outC) != KERN_SUCCESS || !outH)
        return nil;
    VMIAMetalFunctionHandle *fh = [VMIAMetalFunctionHandle new];
    fh->_device = _device;
    fh->_handle = (uint32_t)outH;
    fh->_funcType = fn.functionType;
    fh->_fnName = [fn.name copy];
    return (id<MTLFunctionHandle>)fh;
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)desc stage:(MTLRenderStages)stage {
    (void)stage;
    if (!desc || !_device || !_device->_connect || !_handle) return nil;
    uint64_t inS[3] = {_handle, VMIA_GPU_OBJ_RENDER_PIPELINE, desc.functionCount};
    uint64_t outH = 0;
    uint32_t outC = 1;
    if (IOConnectCallScalarMethod(_device->_connect, VMIA_GPU_OP_CREATE_VISIBLE_FUNC_TABLE, inS, 3, &outH, &outC) != KERN_SUCCESS || !outH)
        return nil;
    VMIAMetalVisibleFunctionTable *vft = [VMIAMetalVisibleFunctionTable new];
    vft->_device = _device;
    vft->_handle = (uint32_t)outH;
    return (id<MTLVisibleFunctionTable>)vft;
}
@end

@implementation VMIAMetalComputePipelineState
VMIA_CATCH_MISSING(_device ? _device->_connect : 0)
- (void)dealloc { if (_handle) [_device destroyHandle:_handle]; }
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return _maxTotalThreadsPerThreadgroup ? _maxTotalThreadsPerThreadgroup : 1024; }
- (NSUInteger)threadExecutionWidth { return _threadExecutionWidth ? _threadExecutionWidth : 32; }
- (NSUInteger)staticThreadgroupMemoryLength { return _staticThreadgroupMemoryLength; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)dims { return dims.width * dims.height * 16; }
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function {
    if (![function isKindOfClass:[VMIAMetalFunction class]] || !_device || !_device->_connect || !_handle) return nil;
    VMIAMetalFunction *fn = (VMIAMetalFunction *)function;
    uint64_t inS[3] = {_handle, VMIA_GPU_OBJ_COMPUTE_PIPELINE, fn->_handle};
    uint64_t outH = 0;
    uint32_t outC = 1;
    if (IOConnectCallScalarMethod(_device->_connect, VMIA_GPU_OP_GET_FUNC_HANDLE, inS, 3, &outH, &outC) != KERN_SUCCESS || !outH)
        return nil;
    VMIAMetalFunctionHandle *fh = [VMIAMetalFunctionHandle new];
    fh->_device = _device;
    fh->_handle = (uint32_t)outH;
    fh->_funcType = fn.functionType;
    fh->_fnName = [fn.name copy];
    return (id<MTLFunctionHandle>)fh;
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)desc {
    if (!desc || !_device || !_device->_connect || !_handle) return nil;
    uint64_t inS[3] = {_handle, VMIA_GPU_OBJ_COMPUTE_PIPELINE, desc.functionCount};
    uint64_t outH = 0;
    uint32_t outC = 1;
    if (IOConnectCallScalarMethod(_device->_connect, VMIA_GPU_OP_CREATE_VISIBLE_FUNC_TABLE, inS, 3, &outH, &outC) != KERN_SUCCESS || !outH)
        return nil;
    VMIAMetalVisibleFunctionTable *vft = [VMIAMetalVisibleFunctionTable new];
    vft->_device = _device;
    vft->_handle = (uint32_t)outH;
    return (id<MTLVisibleFunctionTable>)vft;
}
@end

@implementation VMIAMetalFunctionHandle
VMIA_CATCH_MISSING(_device ? _device->_connect : 0)
- (void)dealloc { if (_handle) [_device destroyHandle:_handle]; }
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (MTLFunctionType)functionType { return _funcType; }
- (NSString *)name { return _fnName; }
@end

@implementation VMIAMetalVisibleFunctionTable
- (void)dealloc { if (_handle) [_device destroyHandle:_handle]; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){(uint64_t)_handle}; }
- (void)setFunction:(id<MTLFunctionHandle>)function atIndex:(NSUInteger)index {
    if (!_device || !_device->_connect || !_handle) return;
    uint32_t fhh = [function isKindOfClass:[VMIAMetalFunctionHandle class]] ? ((VMIAMetalFunctionHandle *)function)->_handle : 0;
    uint64_t inS[3] = {_handle, fhh, index};
    IOConnectCallScalarMethod(_device->_connect, VMIA_GPU_OP_SET_VISIBLE_FUNC, inS, 3, NULL, NULL);
}
- (void)setFunctions:(const id<MTLFunctionHandle> __nullable [__nonnull])functions withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setFunction:functions[i] atIndex:range.location + i];
}
@end

@implementation VMIAMetalIndirectRenderCommand
- (void)reset {
    _pso = nil;
    _vbufMask = 0; _fbufMask = 0;
    for (int i = 0; i < 16; ++i) { _vbufs[i] = nil; _voffs[i] = 0; _fbufs[i] = nil; _foffs[i] = 0; }
    _drawKind = 0;
    _indexBuffer = nil;
}
- (void)copyFrom:(VMIAMetalIndirectRenderCommand *)o {
    if (!o) { [self reset]; return; }
    _pso = o->_pso;
    _vbufMask = o->_vbufMask; _fbufMask = o->_fbufMask;
    for (int i = 0; i < 16; ++i) {
        _vbufs[i] = o->_vbufs[i]; _voffs[i] = o->_voffs[i];
        _fbufs[i] = o->_fbufs[i]; _foffs[i] = o->_foffs[i];
    }
    _drawKind = o->_drawKind; _primType = o->_primType;
    _vertexStart = o->_vertexStart; _vertexCount = o->_vertexCount;
    _instanceCount = o->_instanceCount; _baseInstance = o->_baseInstance; _baseVertex = o->_baseVertex;
    _indexCount = o->_indexCount; _indexBufferOffset = o->_indexBufferOffset;
    _indexType = o->_indexType; _indexBuffer = o->_indexBuffer;
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)p { _pso = p; }
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    if (i < 16) { _vbufs[i] = b; _voffs[i] = o; _vbufMask |= (uint16_t)(1u << i); }
}
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o attributeStride:(NSUInteger)s atIndex:(NSUInteger)i {
    (void)s; [self setVertexBuffer:b offset:o atIndex:i];
}
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    if (i < 16) { _fbufs[i] = b; _foffs[i] = o; _fbufMask |= (uint16_t)(1u << i); }
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)vs vertexCount:(NSUInteger)vc instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi {
    _drawKind = 1; _primType = t; _vertexStart = vs; _vertexCount = vc; _instanceCount = ic; _baseInstance = bi;
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)c indexType:(MTLIndexType)it indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)io instanceCount:(NSUInteger)ic baseVertex:(NSInteger)bv baseInstance:(NSUInteger)bi {
    _drawKind = 2; _primType = t; _indexCount = c; _indexType = it; _indexBuffer = ib;
    _indexBufferOffset = io; _instanceCount = ic; _baseVertex = bv; _baseInstance = bi;
}
@end

@implementation VMIAMetalIndirectComputeCommand
- (void)reset {
    _pso = nil; _bufMask = 0; _tgMemMask = 0; _dispatchKind = 0; _hasBarrier = NO;
    for (int i = 0; i < 16; ++i) { _bufs[i] = nil; _offs[i] = 0; }
    for (int i = 0; i < 8; ++i) _tgMem[i] = 0;
}
- (void)copyFrom:(VMIAMetalIndirectComputeCommand *)o {
    if (!o) { [self reset]; return; }
    _pso = o->_pso; _bufMask = o->_bufMask; _tgMemMask = o->_tgMemMask;
    for (int i = 0; i < 16; ++i) { _bufs[i] = o->_bufs[i]; _offs[i] = o->_offs[i]; }
    for (int i = 0; i < 8; ++i) _tgMem[i] = o->_tgMem[i];
    _dispatchKind = o->_dispatchKind; _grid = o->_grid; _tptg = o->_tptg; _hasBarrier = o->_hasBarrier;
}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)p { _pso = p; }
- (void)setKernelBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    if (i < 16) { _bufs[i] = b; _offs[i] = o; _bufMask |= (uint16_t)(1u << i); }
}
- (void)setKernelBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o attributeStride:(NSUInteger)s atIndex:(NSUInteger)i {
    (void)s; [self setKernelBuffer:b offset:o atIndex:i];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)len atIndex:(NSUInteger)i {
    if (i < 8) { _tgMem[i] = len; _tgMemMask |= (uint8_t)(1u << i); }
}
- (void)concurrentDispatchThreadgroups:(MTLSize)tg threadsPerThreadgroup:(MTLSize)tptg {
    _dispatchKind = 1; _grid = tg; _tptg = tptg;
}
- (void)concurrentDispatchThreads:(MTLSize)th threadsPerThreadgroup:(MTLSize)tptg {
    _dispatchKind = 2; _grid = th; _tptg = tptg;
}
- (void)setBarrier { _hasBarrier = YES; }
- (void)clearBarrier { _hasBarrier = NO; }
- (void)setStageInRegion:(MTLRegion)r { (void)r; }
@end

@implementation VMIAMetalIndirectCommandBuffer
- (void)dealloc { if (_handle) [_device destroyHandle:_handle]; }
- (NSUInteger)size { return _size; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){(uint64_t)_handle}; }
- (id<MTLIndirectRenderCommand>)indirectRenderCommandAtIndex:(NSUInteger)idx {
    if (idx >= _size) return nil;
    if (!_renderCmds) {
        _renderCmds = [NSMutableArray arrayWithCapacity:_size];
        for (NSUInteger i = 0; i < _size; ++i) [_renderCmds addObject:[VMIAMetalIndirectRenderCommand new]];
    }
    return _renderCmds[idx];
}
- (id<MTLIndirectComputeCommand>)indirectComputeCommandAtIndex:(NSUInteger)idx {
    if (idx >= _size) return nil;
    if (!_computeCmds) {
        _computeCmds = [NSMutableArray arrayWithCapacity:_size];
        for (NSUInteger i = 0; i < _size; ++i) [_computeCmds addObject:[VMIAMetalIndirectComputeCommand new]];
    }
    return _computeCmds[idx];
}
- (void)resetWithRange:(NSRange)range {
    NSUInteger end = range.location + range.length;
    if (end > _size) end = _size;
    for (NSUInteger i = range.location; i < end; ++i) {
        if (_renderCmds) [_renderCmds[i] reset];
        if (_computeCmds) [_computeCmds[i] reset];
    }
}
@end

@implementation VMIAMetalSamplerState
VMIA_CATCH_MISSING(_device ? _device->_connect : 0)
- (void)dealloc { if (_handle) [_device destroyHandle:_handle]; }
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
@end

@implementation VMIAMetalFence
VMIA_CATCH_MISSING(_device ? _device->_connect : 0)
- (void)dealloc { if (_handle) [_device destroyHandle:_handle]; }
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
@end

@implementation VMIAMetalEvent
VMIA_CATCH_MISSING(_device ? _device->_connect : 0)
- (void)dealloc { if (_handle) [_device destroyHandle:_handle]; }
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (BOOL)enableBarrier { return NO; }
- (void)setEnableBarrier:(BOOL)e { (void)e; }
- (BOOL)supportsRollback { return NO; }
@end

@implementation VMIAMetalSharedEvent
VMIA_CATCH_MISSING(_device ? _device->_connect : 0)
- (void)dealloc { if (_handle) [_device destroyHandle:_handle]; }
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (uint64_t)signaledValue {
    if (_handle && _device && _device->_connect) {
        uint64_t inS[2] = {_handle, 0};
        uint64_t outV = 0;
        uint32_t outC = 1;
        if (IOConnectCallScalarMethod(_device->_connect, VMIA_GPU_OP_EVENT_OP, inS, 2, &outV, &outC) == KERN_SUCCESS && outC >= 1) {
            _signaledValue = outV;
        }
    }
    return _signaledValue;
}
- (void)setSignaledValue:(uint64_t)v {
    _signaledValue = v;
    if (_handle && _device && _device->_connect) {
        uint64_t inS[3] = {_handle, 1, v};
        IOConnectCallScalarMethod(_device->_connect, VMIA_GPU_OP_EVENT_OP, inS, 3, NULL, NULL);
    }
}
- (uint32_t)eventPort { return 0; }
- (id)IOSurfaceSharedEvent { return self; }
- (BOOL)supportsRollback { return NO; }
- (BOOL)enableBarrier { return NO; }
- (void)setEnableBarrier:(BOOL)e { (void)e; }
- (MTLSharedEventHandle *)newSharedEventHandle { return nil; }
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds {
    if (_handle && _device && _device->_connect) {
        uint64_t inS[4] = {_handle, 2, value, milliseconds};
        uint64_t outV = 0;
        uint32_t outC = 1;
        if (IOConnectCallScalarMethod(_device->_connect, VMIA_GPU_OP_EVENT_OP, inS, 4, &outV, &outC) == KERN_SUCCESS && outC >= 1)
            return outV != 0;
    }
    if (_signaledValue < value) _signaledValue = value;
    return YES;
}
- (void)notifyListener:(MTLSharedEventListener *)listener atValue:(uint64_t)value block:(MTLSharedEventNotificationBlock)block {
    if (!block) return;
    // QuartzCore (CA::CASharedEvent::force_complete) can pass an IOSurfaceSharedEventListener
    // here, which does not implement -[MTLSharedEventListener dispatchQueue].
    dispatch_queue_t q = (listener && [listener respondsToSelector:@selector(dispatchQueue)])
                             ? listener.dispatchQueue
                             : NULL;
    if (!q) q = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
    dispatch_async(q, ^{
        block((id<MTLSharedEvent>)self, value);
    });
}
@end

@implementation VMIAMetalHeap
VMIA_CATCH_MISSING(_device ? _device->_connect : 0)
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
- (NSUInteger)size { return _size; }
- (NSUInteger)usedSize { return 0; }
- (NSUInteger)currentAllocatedSize { return _size; }
- (NSUInteger)maxAvailableSizeWithAlignment:(NSUInteger)alignment { (void)alignment; return _size; }
- (MTLStorageMode)storageMode { return _storageMode; }
- (MTLCPUCacheMode)cpuCacheMode { return _cpuCacheMode; }
- (MTLHazardTrackingMode)hazardTrackingMode { return _hazardTrackingMode; }
- (MTLResourceOptions)resourceOptions { return _resourceOptions; }
- (MTLHeapType)type { return _type; }
- (MTLPurgeableState)setPurgeableState:(MTLPurgeableState)state { (void)state; return MTLPurgeableStateNonVolatile; }
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    return [(id<MTLDevice>)_device newBufferWithLength:length options:options];
}
- (id<MTLBuffer>)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options offset:(NSUInteger)offset {
    (void)offset;
    return [(id<MTLDevice>)_device newBufferWithLength:length options:options];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    return [(id<MTLDevice>)_device newTextureWithDescriptor:desc];
}
- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor offset:(NSUInteger)offset {
    (void)offset;
    return [(id<MTLDevice>)_device newTextureWithDescriptor:descriptor];
}
// MTLHeapSPI
- (NSString *)formattedDescription:(NSUInteger)indent { (void)indent; return [self description]; }
- (MTLResourceOptions)unfilteredResourceOptions { return _resourceOptions; }
- (NSUInteger)protectionOptions { return 0; }
- (id)newAccelerationStructureWithSize:(NSUInteger)size resourceIndex:(NSUInteger)idx { (void)size; (void)idx; return nil; }
- (id)newAccelerationStructureWithSize:(NSUInteger)size offset:(NSUInteger)offset resourceIndex:(NSUInteger)idx { (void)size; (void)offset; (void)idx; return nil; }
- (NSUInteger)memoryPoolId { return 0; }
@end

@implementation VMIAMetalDepthStencilState
- (void)dealloc { if (_handle) [_device destroyHandle:_handle]; }
- (id<MTLDevice>)device { return (id<MTLDevice>)_device; }
@end

@implementation VMIAMetalRenderEncoder
- (void)emitCmd:(const void *)bytes length:(size_t)len {
    if (_subStream) [_subStream appendBytes:bytes length:len];
    else [_cb appendCmd:bytes length:len];
}
- (void)endEncoding {
    if (!_subStream) {
        VmiaGpuCmdHeader cmd = {VMIA_GPU_CMD_END_RENDER_PASS, sizeof(cmd)};
        [_cb appendCmd:&cmd length:sizeof(cmd)];
    }
    _cb = nil;
    [super endEncoding];
}
- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)p {
    if (![p isKindOfClass:[VMIAMetalRenderPipelineState class]]) return;
    [_cb retainResource:p];
    VmiaGpuCmdHandle cmd = {{VMIA_GPU_CMD_SET_RENDER_PIPELINE, sizeof(cmd)}, ((VMIAMetalRenderPipelineState *)p)->_handle, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setDepthStencilState:(id<MTLDepthStencilState>)s {
    if (![s isKindOfClass:[VMIAMetalDepthStencilState class]]) return;
    [_cb retainResource:s];
    VmiaGpuCmdHandle cmd = {{VMIA_GPU_CMD_SET_DEPTH_STENCIL, sizeof(cmd)}, ((VMIAMetalDepthStencilState *)s)->_handle, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setViewport:(MTLViewport)v {
    VmiaGpuCmdViewport cmd = {{VMIA_GPU_CMD_SET_VIEWPORT, sizeof(cmd)}, v.originX, v.originY, v.width, v.height, v.znear, v.zfar};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setScissorRect:(MTLScissorRect)r {
    VmiaGpuCmdScissor cmd = {{VMIA_GPU_CMD_SET_SCISSOR, sizeof(cmd)}, (uint32_t)r.x, (uint32_t)r.y, (uint32_t)r.width, (uint32_t)r.height};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setCullMode:(MTLCullMode)m {
    VmiaGpuCmdU32 cmd = {{VMIA_GPU_CMD_SET_CULL_MODE, sizeof(cmd)}, (uint32_t)m, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setFrontFacingWinding:(MTLWinding)w {
    VmiaGpuCmdU32 cmd = {{VMIA_GPU_CMD_SET_FRONT_FACING, sizeof(cmd)}, (uint32_t)w, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    uint32_t h = 0;
    if (b) {
        if (![b isKindOfClass:[VMIAMetalBuffer class]]) return;
        [_cb retainResource:b];
        h = ((VMIAMetalBuffer *)b)->_handle;
    }
    VmiaGpuCmdBindBuffer cmd = {{VMIA_GPU_CMD_SET_VERTEX_BUFFER, sizeof(cmd)}, h, (uint32_t)i, o, UINT64_MAX};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setVertexBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i {
    uint32_t h = 0;
    if (b) {
        if (![b isKindOfClass:[VMIAMetalBuffer class]]) return;
        [_cb retainResource:b];
        h = ((VMIAMetalBuffer *)b)->_handle;
    }
    VmiaGpuCmdBindBuffer cmd = {{VMIA_GPU_CMD_SET_VERTEX_BUFFER, sizeof(cmd)}, h, (uint32_t)i, o, stride};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setVertexBuffers:(const id<MTLBuffer> __nullable [__nonnull])buffers offsets:(const NSUInteger [__nonnull])offsets attributeStrides:(const NSUInteger [__nonnull])strides withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setVertexBuffer:buffers[i] offset:offsets[i] attributeStride:strides[i] atIndex:range.location + i];
}
- (void)setVertexBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i {
    if (!b || !l) return;
    size_t total = (sizeof(VmiaGpuCmdBindBytes) + l + 7u) & ~7u;
    uint8_t *tmp = calloc(1, total);
    VmiaGpuCmdBindBytes hdr = {{VMIA_GPU_CMD_SET_VERTEX_BYTES, (uint32_t)total}, (uint32_t)i, (uint32_t)l, UINT64_MAX};
    memcpy(tmp, &hdr, sizeof(hdr));
    memcpy(tmp + sizeof(hdr), b, l);
    [self emitCmd:tmp length:total];
    free(tmp);
}
- (void)setVertexBytes:(const void *)b length:(NSUInteger)l attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i {
    if (!b || !l) return;
    size_t total = (sizeof(VmiaGpuCmdBindBytes) + l + 7u) & ~7u;
    uint8_t *tmp = calloc(1, total);
    VmiaGpuCmdBindBytes hdr = {{VMIA_GPU_CMD_SET_VERTEX_BYTES, (uint32_t)total}, (uint32_t)i, (uint32_t)l, stride};
    memcpy(tmp, &hdr, sizeof(hdr));
    memcpy(tmp + sizeof(hdr), b, l);
    [self emitCmd:tmp length:total];
    free(tmp);
}
- (void)setFragmentBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    uint32_t h = 0;
    if (b) {
        if (![b isKindOfClass:[VMIAMetalBuffer class]]) return;
        [_cb retainResource:b];
        h = ((VMIAMetalBuffer *)b)->_handle;
    }
    VmiaGpuCmdBindBuffer cmd = {{VMIA_GPU_CMD_SET_FRAGMENT_BUFFER, sizeof(cmd)}, h, (uint32_t)i, o, UINT64_MAX};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setFragmentBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i {
    if (!b || !l) return;
    size_t total = (sizeof(VmiaGpuCmdBindBytes) + l + 7u) & ~7u;
    uint8_t *tmp = calloc(1, total);
    VmiaGpuCmdBindBytes hdr = {{VMIA_GPU_CMD_SET_FRAGMENT_BYTES, (uint32_t)total}, (uint32_t)i, (uint32_t)l, UINT64_MAX};
    memcpy(tmp, &hdr, sizeof(hdr));
    memcpy(tmp + sizeof(hdr), b, l);
    [self emitCmd:tmp length:total];
    free(tmp);
}
- (void)setFragmentTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {
    uint32_t h = 0;
    if (t) {
        if (![t isKindOfClass:[VMIAMetalTexture class]]) return;
        [_cb retainResource:t];
        h = ((VMIAMetalTexture *)t)->_handle;
    }
    VmiaGpuCmdBindSlot cmd = {{VMIA_GPU_CMD_SET_FRAGMENT_TEXTURE, sizeof(cmd)}, h, (uint32_t)i};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setFragmentTexture:(id<MTLTexture>)t atTextureIndex:(NSUInteger)ti samplerState:(id<MTLSamplerState>)s atSamplerIndex:(NSUInteger)si {
    [self setFragmentTexture:t atIndex:ti];
    [self setFragmentSamplerState:s atIndex:si];
}
- (void)setVertexTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {
    uint32_t h = 0;
    if (t) {
        if (![t isKindOfClass:[VMIAMetalTexture class]]) return;
        [_cb retainResource:t];
        h = ((VMIAMetalTexture *)t)->_handle;
    }
    VmiaGpuCmdBindSlot cmd = {{VMIA_GPU_CMD_SET_VERTEX_TEXTURE, sizeof(cmd)}, h, (uint32_t)i};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {
    uint32_t h = 0;
    if (s) {
        if (![s isKindOfClass:[VMIAMetalSamplerState class]]) return;
        [_cb retainResource:s];
        h = ((VMIAMetalSamplerState *)s)->_handle;
    }
    VmiaGpuCmdBindSlot cmd = {{VMIA_GPU_CMD_SET_FRAGMENT_SAMPLER, sizeof(cmd)}, h, (uint32_t)i};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {
    uint32_t h = 0;
    if (s) {
        if (![s isKindOfClass:[VMIAMetalSamplerState class]]) return;
        [_cb retainResource:s];
        h = ((VMIAMetalSamplerState *)s)->_handle;
    }
    VmiaGpuCmdBindSlot cmd = {{VMIA_GPU_CMD_SET_VERTEX_SAMPLER, sizeof(cmd)}, h, (uint32_t)i};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setVertexBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {
    VmiaGpuCmdBindBuffer cmd = {{VMIA_GPU_CMD_SET_VERTEX_BUFFER_OFFSET, sizeof(cmd)}, 0, (uint32_t)i, o, UINT64_MAX};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setVertexBufferOffset:(NSUInteger)o attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i {
    VmiaGpuCmdBindBuffer cmd = {{VMIA_GPU_CMD_SET_VERTEX_BUFFER_OFFSET, sizeof(cmd)}, 0, (uint32_t)i, o, stride};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setFragmentBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {
    VmiaGpuCmdBindBuffer cmd = {{VMIA_GPU_CMD_SET_FRAGMENT_BUFFER_OFFSET, sizeof(cmd)}, 0, (uint32_t)i, o, UINT64_MAX};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c {
    [self drawPrimitives:t vertexStart:s vertexCount:c instanceCount:1 baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c instanceCount:(NSUInteger)ic {
    [self drawPrimitives:t vertexStart:s vertexCount:c instanceCount:ic baseInstance:0];
}
- (void)drawPrimitives:(MTLPrimitiveType)t vertexStart:(NSUInteger)s vertexCount:(NSUInteger)c instanceCount:(NSUInteger)ic baseInstance:(NSUInteger)bi {
    VmiaGpuCmdDrawPrimitives cmd = {{VMIA_GPU_CMD_DRAW_PRIMITIVES, sizeof(cmd)}, (uint32_t)t, (uint32_t)s, (uint32_t)c, (uint32_t)ic, (uint32_t)bi, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)c indexType:(MTLIndexType)it indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)io {
    [self drawIndexedPrimitives:t indexCount:c indexType:it indexBuffer:ib indexBufferOffset:io instanceCount:1 baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)c indexType:(MTLIndexType)it indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)io instanceCount:(NSUInteger)ic {
    [self drawIndexedPrimitives:t indexCount:c indexType:it indexBuffer:ib indexBufferOffset:io instanceCount:ic baseVertex:0 baseInstance:0];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexCount:(NSUInteger)c indexType:(MTLIndexType)it indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)io instanceCount:(NSUInteger)ic baseVertex:(NSInteger)bv baseInstance:(NSUInteger)bi {
    if (![ib isKindOfClass:[VMIAMetalBuffer class]]) return;
    [_cb retainResource:ib];
    VmiaGpuCmdDrawIndexed cmd = {{VMIA_GPU_CMD_DRAW_INDEXED, sizeof(cmd)}, (uint32_t)t, (uint32_t)c, (uint32_t)it,
                                 ((VMIAMetalBuffer *)ib)->_handle, io, (uint32_t)ic, (int32_t)bv, (uint32_t)bi, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
VMIA_CATCH_MISSING((_cb && _cb->_vmiaQueue && _cb->_vmiaQueue->_vmiaDevice) ? _cb->_vmiaQueue->_vmiaDevice->_connect : 0)
- (void)setVertexBuffers:(const id<MTLBuffer> __nullable [__nonnull])buffers offsets:(const NSUInteger [__nonnull])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setVertexBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setFragmentBuffers:(const id<MTLBuffer> __nullable [__nonnull])buffers offsets:(const NSUInteger [__nonnull])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setFragmentBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setVertexTextures:(const id<MTLTexture> __nullable [__nonnull])textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setVertexTexture:textures[i] atIndex:range.location + i];
}
- (void)setFragmentTextures:(const id<MTLTexture> __nullable [__nonnull])textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setFragmentTexture:textures[i] atIndex:range.location + i];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __nullable [__nonnull])samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setVertexSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __nullable [__nonnull])samplers withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setFragmentSamplerState:samplers[i] atIndex:range.location + i];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)idx {
    if (![s isKindOfClass:[VMIAMetalSamplerState class]]) return;
    [_cb retainResource:s];
    VmiaGpuCmdSamplerLod cmd = {{VMIA_GPU_CMD_SET_FRAGMENT_SAMPLER, sizeof(cmd)},
                                ((VMIAMetalSamplerState *)s)->_handle, (uint32_t)idx, lo, hi, 1u, 0u};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setFragmentSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi lodBias:(float)bias atIndex:(NSUInteger)idx {
    (void)bias;
    [self setFragmentSamplerState:s lodMinClamp:lo lodMaxClamp:hi atIndex:idx];
}
- (void)setFragmentSamplerStates:(const id<MTLSamplerState> __nullable [__nonnull])s lodMinClamps:(const float [__nonnull])lo lodMaxClamps:(const float [__nonnull])hi withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        if (s[i]) [self setFragmentSamplerState:s[i] lodMinClamp:lo[i] lodMaxClamp:hi[i] atIndex:r.location + i];
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)idx {
    if (![s isKindOfClass:[VMIAMetalSamplerState class]]) return;
    [_cb retainResource:s];
    VmiaGpuCmdSamplerLod cmd = {{VMIA_GPU_CMD_SET_VERTEX_SAMPLER, sizeof(cmd)},
                                ((VMIAMetalSamplerState *)s)->_handle, (uint32_t)idx, lo, hi, 1u, 0u};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setVertexSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi lodBias:(float)bias atIndex:(NSUInteger)idx {
    (void)bias;
    [self setVertexSamplerState:s lodMinClamp:lo lodMaxClamp:hi atIndex:idx];
}
- (void)setVertexSamplerStates:(const id<MTLSamplerState> __nullable [__nonnull])s lodMinClamps:(const float [__nonnull])lo lodMaxClamps:(const float [__nonnull])hi withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        if (s[i]) [self setVertexSamplerState:s[i] lodMinClamp:lo[i] lodMaxClamp:hi[i] atIndex:r.location + i];
}
- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count {
    if (!viewports || !count) return;
    if (count == 1) { [self setViewport:viewports[0]]; return; }
    if (count > 16) count = 16;
    size_t total = (sizeof(VmiaGpuCmdViewports) + count * sizeof(VmiaGpuViewportItem) + 7u) & ~7u;
    uint8_t *tmp = calloc(1, total);
    VmiaGpuCmdViewports hdr = {{VMIA_GPU_CMD_SET_VIEWPORTS, (uint32_t)total}, (uint32_t)count, 0};
    memcpy(tmp, &hdr, sizeof(hdr));
    VmiaGpuViewportItem *out = (VmiaGpuViewportItem *)(tmp + sizeof(hdr));
    for (NSUInteger i = 0; i < count; ++i) {
        out[i] = (VmiaGpuViewportItem){viewports[i].originX, viewports[i].originY, viewports[i].width,
                                       viewports[i].height, viewports[i].znear, viewports[i].zfar};
    }
    [self emitCmd:tmp length:total];
    free(tmp);
}
- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count {
    if (!rects || !count) return;
    if (count == 1) { [self setScissorRect:rects[0]]; return; }
    if (count > 16) count = 16;
    size_t total = (sizeof(VmiaGpuCmdScissorRects) + count * sizeof(VmiaGpuScissorItem) + 7u) & ~7u;
    uint8_t *tmp = calloc(1, total);
    VmiaGpuCmdScissorRects hdr = {{VMIA_GPU_CMD_SET_SCISSOR_RECTS, (uint32_t)total}, (uint32_t)count, 0};
    memcpy(tmp, &hdr, sizeof(hdr));
    VmiaGpuScissorItem *out = (VmiaGpuScissorItem *)(tmp + sizeof(hdr));
    for (NSUInteger i = 0; i < count; ++i) {
        out[i] = (VmiaGpuScissorItem){(uint32_t)rects[i].x, (uint32_t)rects[i].y,
                                      (uint32_t)rects[i].width, (uint32_t)rects[i].height};
    }
    [self emitCmd:tmp length:total];
    free(tmp);
}
- (void)drawPrimitives:(MTLPrimitiveType)t indirectBuffer:(id<MTLBuffer>)ib indirectBufferOffset:(NSUInteger)io {
    if (![ib isKindOfClass:[VMIAMetalBuffer class]]) return;
    [_cb retainResource:ib];
    VmiaGpuCmdDrawIndirect cmd = {{VMIA_GPU_CMD_DRAW_INDIRECT, sizeof(cmd)}, (uint32_t)t, ((VMIAMetalBuffer *)ib)->_handle, io};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)drawIndexedPrimitives:(MTLPrimitiveType)t indexType:(MTLIndexType)it indexBuffer:(id<MTLBuffer>)ib indexBufferOffset:(NSUInteger)io indirectBuffer:(id<MTLBuffer>)ind indirectBufferOffset:(NSUInteger)indo {
    if (![ib isKindOfClass:[VMIAMetalBuffer class]] || ![ind isKindOfClass:[VMIAMetalBuffer class]]) return;
    [_cb retainResource:ib];
    [_cb retainResource:ind];
    VmiaGpuCmdDrawIndexedIndirect cmd = {{VMIA_GPU_CMD_DRAW_INDEXED_INDIRECT, sizeof(cmd)}, (uint32_t)t, (uint32_t)it,
                                         ((VMIAMetalBuffer *)ib)->_handle, ((VMIAMetalBuffer *)ind)->_handle, io, indo};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setTriangleFillMode:(MTLTriangleFillMode)m {
    VmiaGpuCmdU32 cmd = {{VMIA_GPU_CMD_SET_TRIANGLE_FILL_MODE, sizeof(cmd)}, (uint32_t)m, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setDepthClipMode:(MTLDepthClipMode)m {
    VmiaGpuCmdU32 cmd = {{VMIA_GPU_CMD_SET_DEPTH_CLIP_MODE, sizeof(cmd)}, (uint32_t)m, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setDepthBias:(float)db slopeScale:(float)ss clamp:(float)c {
    VmiaGpuCmdDepthBias cmd = {{VMIA_GPU_CMD_SET_DEPTH_BIAS, sizeof(cmd)}, db, ss, c, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setStencilReferenceValue:(uint32_t)v {
    VmiaGpuCmdU32 cmd = {{VMIA_GPU_CMD_SET_STENCIL_REF, sizeof(cmd)}, v, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setStencilFrontReferenceValue:(uint32_t)f backReferenceValue:(uint32_t)b {
    VmiaGpuCmdU32 cmd = {{VMIA_GPU_CMD_SET_STENCIL_REF, sizeof(cmd)}, f, b | 0x80000000u};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    VmiaGpuCmdBlendColor cmd = {{VMIA_GPU_CMD_SET_BLEND_COLOR, sizeof(cmd)}, r, g, b, a};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setColorStoreAction:(MTLStoreAction)a atIndex:(NSUInteger)i {
    VmiaGpuCmdU32Pair cmd = {{VMIA_GPU_CMD_SET_COLOR_STORE_ACTION, sizeof(cmd)}, (uint32_t)a, (uint32_t)i};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setDepthStoreAction:(MTLStoreAction)a {
    VmiaGpuCmdU32 cmd = {{VMIA_GPU_CMD_SET_DEPTH_STORE_ACTION, sizeof(cmd)}, (uint32_t)a, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setStencilStoreAction:(MTLStoreAction)a {
    VmiaGpuCmdU32 cmd = {{VMIA_GPU_CMD_SET_STENCIL_STORE_ACTION, sizeof(cmd)}, (uint32_t)a, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)o atIndex:(NSUInteger)i {
    VmiaGpuCmdU32Pair cmd = {{VMIA_GPU_CMD_SET_COLOR_STORE_ACTION_OPTS, sizeof(cmd)}, (uint32_t)o, (uint32_t)i};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)o {
    VmiaGpuCmdU32 cmd = {{VMIA_GPU_CMD_SET_DEPTH_STORE_ACTION_OPTS, sizeof(cmd)}, (uint32_t)o, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)o {
    VmiaGpuCmdU32 cmd = {{VMIA_GPU_CMD_SET_STENCIL_STORE_ACTION_OPTS, sizeof(cmd)}, (uint32_t)o, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {
    VmiaGpuCmdVisibilityMode cmd = {{VMIA_GPU_CMD_SET_VISIBILITY_RESULT_MODE, sizeof(cmd)}, (uint32_t)mode, 0, offset};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)updateFence:(id<MTLFence>)f afterStages:(MTLRenderStages)s {
    if (![f isKindOfClass:[VMIAMetalFence class]] || !((VMIAMetalFence *)f)->_handle) return;
    [_cb retainResource:f];
    VmiaGpuCmdFenceOp cmd = {{VMIA_GPU_CMD_UPDATE_FENCE, sizeof(cmd)}, ((VMIAMetalFence *)f)->_handle, (uint32_t)s, 0, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)waitForFence:(id<MTLFence>)f beforeStages:(MTLRenderStages)s {
    if (![f isKindOfClass:[VMIAMetalFence class]] || !((VMIAMetalFence *)f)->_handle) return;
    [_cb retainResource:f];
    VmiaGpuCmdFenceOp cmd = {{VMIA_GPU_CMD_WAIT_FENCE, sizeof(cmd)}, ((VMIAMetalFence *)f)->_handle, (uint32_t)s, 0, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u {
    [self useResource:r usage:u stages:0];
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u stages:(MTLRenderStages)s {
    uint32_t kind = 0, h = 0;
    if ([r isKindOfClass:[VMIAMetalBuffer class]]) { kind = VMIA_GPU_OBJ_BUFFER; h = ((VMIAMetalBuffer *)r)->_handle; }
    else if ([r isKindOfClass:[VMIAMetalTexture class]]) { kind = VMIA_GPU_OBJ_TEXTURE; h = ((VMIAMetalTexture *)r)->_handle; }
    if (!h) return;
    [_cb retainResource:r];
    VmiaGpuCmdUseResource cmd = {{VMIA_GPU_CMD_USE_RESOURCE, sizeof(cmd)}, h, kind, (uint32_t)u, (uint32_t)s, 0, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)useResources:(const id<MTLResource> __nonnull [__nonnull])r count:(NSUInteger)c usage:(MTLResourceUsage)u {
    for (NSUInteger i = 0; i < c; ++i) [self useResource:r[i] usage:u stages:0];
}
- (void)useResources:(const id<MTLResource> __nonnull [__nonnull])r count:(NSUInteger)c usage:(MTLResourceUsage)u stages:(MTLRenderStages)s {
    for (NSUInteger i = 0; i < c; ++i) [self useResource:r[i] usage:u stages:s];
}
- (void)useHeap:(id<MTLHeap>)h { (void)h; }
- (void)useHeap:(id<MTLHeap>)h stages:(MTLRenderStages)s { (void)h; (void)s; }
- (void)useHeaps:(const id<MTLHeap> __nonnull [__nonnull])h count:(NSUInteger)c { (void)h; (void)c; }
- (void)useHeaps:(const id<MTLHeap> __nonnull [__nonnull])h count:(NSUInteger)c stages:(MTLRenderStages)s { (void)h; (void)c; (void)s; }
// Tile shader encoding (Apple Silicon TBDR)
- (void)setTileBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    uint32_t h = 0;
    if (b) {
        if (![b isKindOfClass:[VMIAMetalBuffer class]]) return;
        [_cb retainResource:b];
        h = ((VMIAMetalBuffer *)b)->_handle;
    }
    VmiaGpuCmdBindBuffer cmd = {{VMIA_GPU_CMD_SET_TILE_BUFFER, sizeof(cmd)}, h, (uint32_t)i, o, UINT64_MAX};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setTileBuffers:(const id<MTLBuffer> __nullable [__nonnull])buffers offsets:(const NSUInteger [__nonnull])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setTileBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setTileBufferOffset:(NSUInteger)o atIndex:(NSUInteger)i {
    VmiaGpuCmdBindBuffer cmd = {{VMIA_GPU_CMD_SET_TILE_BUFFER_OFFSET, sizeof(cmd)}, 0, (uint32_t)i, o, UINT64_MAX};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setTileBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i {
    if (!b || !l) return;
    size_t total = (sizeof(VmiaGpuCmdBindBytes) + l + 7u) & ~7u;
    uint8_t *tmp = calloc(1, total);
    VmiaGpuCmdBindBytes hdr = {{VMIA_GPU_CMD_SET_TILE_BYTES, (uint32_t)total}, (uint32_t)i, (uint32_t)l, UINT64_MAX};
    memcpy(tmp, &hdr, sizeof(hdr));
    memcpy(tmp + sizeof(hdr), b, l);
    [self emitCmd:tmp length:total];
    free(tmp);
}
- (void)setTileTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {
    uint32_t h = 0;
    if (t) {
        if (![t isKindOfClass:[VMIAMetalTexture class]]) return;
        [_cb retainResource:t];
        h = ((VMIAMetalTexture *)t)->_handle;
    }
    VmiaGpuCmdBindSlot cmd = {{VMIA_GPU_CMD_SET_TILE_TEXTURE, sizeof(cmd)}, h, (uint32_t)i};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setTileTextures:(const id<MTLTexture> __nullable [__nonnull])textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setTileTexture:textures[i] atIndex:range.location + i];
}
- (void)setTileSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)i {
    uint32_t h = 0;
    if (s) {
        if (![s isKindOfClass:[VMIAMetalSamplerState class]]) return;
        [_cb retainResource:s];
        h = ((VMIAMetalSamplerState *)s)->_handle;
    }
    VmiaGpuCmdSamplerLod cmd = {{VMIA_GPU_CMD_SET_TILE_SAMPLER, sizeof(cmd)}, h, (uint32_t)i, 0.0f, 1000.0f, 0u, 0u};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setTileSamplerStates:(const id<MTLSamplerState> __nullable [__nonnull])s withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setTileSamplerState:s[i] atIndex:r.location + i];
}
- (void)setTileSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)i {
    uint32_t h = 0;
    if (s) {
        if (![s isKindOfClass:[VMIAMetalSamplerState class]]) return;
        [_cb retainResource:s];
        h = ((VMIAMetalSamplerState *)s)->_handle;
    }
    VmiaGpuCmdSamplerLod cmd = {{VMIA_GPU_CMD_SET_TILE_SAMPLER, sizeof(cmd)}, h, (uint32_t)i, lo, hi, 1u, 0u};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setTileSamplerStates:(const id<MTLSamplerState> __nullable [__nonnull])s lodMinClamps:(const float [__nonnull])lo lodMaxClamps:(const float [__nonnull])hi withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setTileSamplerState:s[i] lodMinClamp:lo[i] lodMaxClamp:hi[i] atIndex:r.location + i];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)length offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    VmiaGpuCmdRenderTgMem cmd = {{VMIA_GPU_CMD_SET_RENDER_THREADGROUP_MEM, sizeof(cmd)}, (uint32_t)length, (uint32_t)offset, (uint32_t)index, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)dispatchThreadsPerTile:(MTLSize)threadsPerTile {
    VmiaGpuCmdDispatch cmd = {{VMIA_GPU_CMD_DISPATCH_THREADS_PER_TILE, sizeof(cmd)},
                              0, 0, 0, (uint32_t)threadsPerTile.width, (uint32_t)threadsPerTile.height, (uint32_t)threadsPerTile.depth};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
// Tessellation, Vertex Amplification, Visible Function Tables, and ICB execution
- (void)setTessellationFactorBuffer:(id<MTLBuffer>)buffer offset:(NSUInteger)offset instanceStride:(NSUInteger)instanceStride {
    uint32_t h = 0;
    if (buffer) {
        if (![buffer isKindOfClass:[VMIAMetalBuffer class]]) return;
        [_cb retainResource:buffer];
        h = ((VMIAMetalBuffer *)buffer)->_handle;
    }
    VmiaGpuCmdTessFactorBuf cmd = {{VMIA_GPU_CMD_SET_TESSELLATION_FACTOR_BUF, sizeof(cmd)}, h, (uint32_t)instanceStride, offset};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setTessellationFactorScale:(float)scale {
    VmiaGpuCmdFloat cmd = {{VMIA_GPU_CMD_SET_TESSELLATION_FACTOR_SCALE, sizeof(cmd)}, scale, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)drawPatches:(NSUInteger)numberOfPatchControlPoints patchStart:(NSUInteger)patchStart patchCount:(NSUInteger)patchCount patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset instanceCount:(NSUInteger)instanceCount baseInstance:(NSUInteger)baseInstance {
    uint32_t pib = 0;
    if ([patchIndexBuffer isKindOfClass:[VMIAMetalBuffer class]]) {
        [_cb retainResource:patchIndexBuffer];
        pib = ((VMIAMetalBuffer *)patchIndexBuffer)->_handle;
    }
    VmiaGpuCmdDrawPatches cmd = {{VMIA_GPU_CMD_DRAW_PATCHES, sizeof(cmd)}, (uint32_t)numberOfPatchControlPoints,
                                 (uint32_t)patchStart, (uint32_t)patchCount, pib, patchIndexBufferOffset,
                                 0, (uint32_t)instanceCount, 0, (uint32_t)baseInstance, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)drawIndexedPatches:(NSUInteger)numberOfPatchControlPoints patchStart:(NSUInteger)patchStart patchCount:(NSUInteger)patchCount patchIndexBuffer:(id<MTLBuffer>)patchIndexBuffer patchIndexBufferOffset:(NSUInteger)patchIndexBufferOffset controlPointIndexBuffer:(id<MTLBuffer>)controlPointIndexBuffer controlPointIndexBufferOffset:(NSUInteger)controlPointIndexBufferOffset instanceCount:(NSUInteger)instanceCount baseInstance:(NSUInteger)baseInstance {
    if (![controlPointIndexBuffer isKindOfClass:[VMIAMetalBuffer class]]) return;
    [_cb retainResource:controlPointIndexBuffer];
    uint32_t pib = 0;
    if ([patchIndexBuffer isKindOfClass:[VMIAMetalBuffer class]]) {
        [_cb retainResource:patchIndexBuffer];
        pib = ((VMIAMetalBuffer *)patchIndexBuffer)->_handle;
    }
    VmiaGpuCmdDrawPatches cmd = {{VMIA_GPU_CMD_DRAW_INDEXED_PATCHES, sizeof(cmd)}, (uint32_t)numberOfPatchControlPoints,
                                 (uint32_t)patchStart, (uint32_t)patchCount, pib, patchIndexBufferOffset,
                                 ((VMIAMetalBuffer *)controlPointIndexBuffer)->_handle, (uint32_t)instanceCount,
                                 controlPointIndexBufferOffset, (uint32_t)baseInstance, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setVertexAmplificationCount:(NSUInteger)count viewMappings:(const MTLVertexAmplificationViewMapping *)viewMappings {
    VmiaGpuCmdVertexAmp cmd = {{VMIA_GPU_CMD_SET_VERTEX_AMP_COUNT, sizeof(cmd)}, (uint32_t)(count > 4 ? 4 : count), 0, {0}, {0}};
    if (viewMappings && count > 0) {
        cmd.has_mappings = 1;
        for (uint32_t i = 0; i < cmd.count; ++i) {
            cmd.viewport_indices[i] = viewMappings[i].viewportArrayIndexOffset;
            cmd.rt_array_indices[i] = viewMappings[i].renderTargetArrayIndexOffset;
        }
    }
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setVertexVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)idx {
    uint32_t h = [t isKindOfClass:[VMIAMetalVisibleFunctionTable class]] ? ((VMIAMetalVisibleFunctionTable *)t)->_handle : 0;
    if (h) [_cb retainResource:t];
    VmiaGpuCmdBindVft cmd = {{VMIA_GPU_CMD_SET_VISIBLE_FUNC_TABLE, sizeof(cmd)}, h, (uint32_t)idx, 0, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setFragmentVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)idx {
    uint32_t h = [t isKindOfClass:[VMIAMetalVisibleFunctionTable class]] ? ((VMIAMetalVisibleFunctionTable *)t)->_handle : 0;
    if (h) [_cb retainResource:t];
    VmiaGpuCmdBindVft cmd = {{VMIA_GPU_CMD_SET_VISIBLE_FUNC_TABLE, sizeof(cmd)}, h, (uint32_t)idx, 1, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)setTileVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)idx {
    uint32_t h = [t isKindOfClass:[VMIAMetalVisibleFunctionTable class]] ? ((VMIAMetalVisibleFunctionTable *)t)->_handle : 0;
    if (h) [_cb retainResource:t];
    VmiaGpuCmdBindVft cmd = {{VMIA_GPU_CMD_SET_VISIBLE_FUNC_TABLE, sizeof(cmd)}, h, (uint32_t)idx, 3, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range {
    if (![icb isKindOfClass:[VMIAMetalIndirectCommandBuffer class]]) return;
    VMIAMetalIndirectCommandBuffer *vicb = (VMIAMetalIndirectCommandBuffer *)icb;
    [_cb retainResource:icb];
    if (vicb->_renderCmds) {
        NSUInteger end = range.location + range.length;
        if (end > vicb->_size) end = vicb->_size;
        for (NSUInteger idx = range.location; idx < end; ++idx) {
            VMIAMetalIndirectRenderCommand *rc = vicb->_renderCmds[idx];
            if (!rc || rc->_drawKind == 0) continue;
            if (!vicb->_inheritPipelineState && rc->_pso) [self setRenderPipelineState:rc->_pso];
            if (!vicb->_inheritBuffers) {
                for (NSUInteger bi = 0; bi < 16; ++bi) {
                    if (rc->_vbufMask & (1u << bi)) [self setVertexBuffer:rc->_vbufs[bi] offset:rc->_voffs[bi] atIndex:bi];
                    if (rc->_fbufMask & (1u << bi)) [self setFragmentBuffer:rc->_fbufs[bi] offset:rc->_foffs[bi] atIndex:bi];
                }
            }
            if (rc->_drawKind == 1) {
                [self drawPrimitives:rc->_primType vertexStart:rc->_vertexStart vertexCount:rc->_vertexCount
                       instanceCount:rc->_instanceCount baseInstance:rc->_baseInstance];
            } else if (rc->_drawKind == 2 && rc->_indexBuffer) {
                [self drawIndexedPrimitives:rc->_primType indexCount:rc->_indexCount indexType:rc->_indexType
                                indexBuffer:rc->_indexBuffer indexBufferOffset:rc->_indexBufferOffset
                              instanceCount:rc->_instanceCount baseVertex:rc->_baseVertex baseInstance:rc->_baseInstance];
            }
        }
        return;
    }
    VmiaGpuCmdExecIcb cmd = {{VMIA_GPU_CMD_EXEC_ICB, sizeof(cmd)}, vicb->_handle,
                             0, (uint32_t)range.location, (uint32_t)range.length, 0, 0, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb indirectBuffer:(id<MTLBuffer>)ib indirectBufferOffset:(NSUInteger)off {
    if (![icb isKindOfClass:[VMIAMetalIndirectCommandBuffer class]] || ![ib isKindOfClass:[VMIAMetalBuffer class]]) return;
    VMIAMetalIndirectCommandBuffer *vicb = (VMIAMetalIndirectCommandBuffer *)icb;
    VMIAMetalBuffer *vib = (VMIAMetalBuffer *)ib;
    if (vicb->_renderCmds && vib.contents && off + 8 <= vib.length) {
        const uint32_t *rng = (const uint32_t *)((const uint8_t *)vib.contents + off);
        [self executeCommandsInBuffer:icb withRange:NSMakeRange(rng[0], rng[1])];
        return;
    }
    [_cb retainResource:icb];
    [_cb retainResource:ib];
    VmiaGpuCmdExecIcb cmd = {{VMIA_GPU_CMD_EXEC_ICB, sizeof(cmd)}, vicb->_handle,
                             0, 0, 0, vib->_handle, 0, off};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)s afterStages:(MTLRenderStages)a beforeStages:(MTLRenderStages)b {
    VmiaGpuCmdBarrier cmd = {{VMIA_GPU_CMD_MEMORY_BARRIER, sizeof(cmd)}, (uint32_t)s, (uint32_t)a, (uint32_t)b, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)memoryBarrierWithResources:(const id<MTLResource> __nonnull [__nonnull])r count:(NSUInteger)c afterStages:(MTLRenderStages)a beforeStages:(MTLRenderStages)b {
    (void)r; (void)c;
    MTLBarrierScope scope = MTLBarrierScopeTextures | MTLBarrierScopeBuffers;
#if !TARGET_OS_SIMULATOR
    scope |= MTLBarrierScopeRenderTargets;
#endif
    [self memoryBarrierWithScope:scope afterStages:a beforeStages:b];
}
- (void)textureBarrier {
    VmiaGpuCmdBarrier cmd = {{VMIA_GPU_CMD_MEMORY_BARRIER, sizeof(cmd)}, 0, 0, 0, 0};
    [self emitCmd:&cmd length:sizeof(cmd)];
}
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)s { (void)s; }
- (NSUInteger)tileWidth { return 32; }
- (NSUInteger)tileHeight { return 32; }
- (void)setDepthCleared {}
- (void)setStencilCleared {}
- (void)setPointSize:(float)sz { (void)sz; }
- (void)setViewportTransformEnabled:(BOOL)e { (void)e; }
- (void)enableNullBufferBinds:(BOOL)e { (void)e; }
- (void)useResourceGroup:(id)g usage:(MTLResourceUsage)u stages:(MTLRenderStages)s { (void)g; (void)u; (void)s; }
@end

@implementation VMIAMetalParallelRenderEncoder
VMIA_CATCH_MISSING((_cb && _cb->_vmiaQueue && _cb->_vmiaQueue->_vmiaDevice) ? _cb->_vmiaQueue->_vmiaDevice->_connect : 0)
- (id<MTLRenderCommandEncoder>)renderCommandEncoder {
    VMIAMetalRenderEncoder *enc = [[VMIAMetalRenderEncoder alloc] initWithCommandBuffer:(id<MTLCommandBuffer>)_cb];
    enc->_cb = _cb;
    enc->_subStream = [NSMutableData dataWithCapacity:1024];
    if (!_subEncoders) _subEncoders = [NSMutableArray array];
    [_subEncoders addObject:enc];
    return (id<MTLRenderCommandEncoder>)enc;
}
- (void)setColorStoreAction:(MTLStoreAction)a atIndex:(NSUInteger)i {
    VmiaGpuCmdU32Pair cmd = {{VMIA_GPU_CMD_SET_COLOR_STORE_ACTION, sizeof(cmd)}, (uint32_t)a, (uint32_t)i};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)setDepthStoreAction:(MTLStoreAction)a {
    VmiaGpuCmdU32 cmd = {{VMIA_GPU_CMD_SET_DEPTH_STORE_ACTION, sizeof(cmd)}, (uint32_t)a, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)setStencilStoreAction:(MTLStoreAction)a {
    VmiaGpuCmdU32 cmd = {{VMIA_GPU_CMD_SET_STENCIL_STORE_ACTION, sizeof(cmd)}, (uint32_t)a, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)setColorStoreActionOptions:(MTLStoreActionOptions)o atIndex:(NSUInteger)i {
    VmiaGpuCmdU32Pair cmd = {{VMIA_GPU_CMD_SET_COLOR_STORE_ACTION_OPTS, sizeof(cmd)}, (uint32_t)o, (uint32_t)i};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)setDepthStoreActionOptions:(MTLStoreActionOptions)o {
    VmiaGpuCmdU32 cmd = {{VMIA_GPU_CMD_SET_DEPTH_STORE_ACTION_OPTS, sizeof(cmd)}, (uint32_t)o, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)setStencilStoreActionOptions:(MTLStoreActionOptions)o {
    VmiaGpuCmdU32 cmd = {{VMIA_GPU_CMD_SET_STENCIL_STORE_ACTION_OPTS, sizeof(cmd)}, (uint32_t)o, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)endEncoding {
    for (VMIAMetalRenderEncoder *sub in _subEncoders) {
        if (sub->_subStream.length > 0)
            [_cb appendCmd:sub->_subStream.bytes length:sub->_subStream.length];
    }
    _subEncoders = nil;
    VmiaGpuCmdHeader cmd = {VMIA_GPU_CMD_END_RENDER_PASS, sizeof(cmd)};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
    _cb = nil;
    [super endEncoding];
}
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)s { (void)s; }
@end

@implementation VMIAMetalBlitEncoder
VMIA_CATCH_MISSING((_cb && _cb->_vmiaQueue && _cb->_vmiaQueue->_vmiaDevice) ? _cb->_vmiaQueue->_vmiaDevice->_connect : 0)
- (void)endEncoding { _cb = nil; [super endEncoding]; }
- (void)synchronizeResource:(id<MTLResource>)r { (void)r; }
- (void)synchronizeTexture:(id<MTLTexture>)t slice:(NSUInteger)s level:(NSUInteger)l { (void)t; (void)s; (void)l; }
- (void)updateFence:(id<MTLFence>)f {
    if (![f isKindOfClass:[VMIAMetalFence class]] || !((VMIAMetalFence *)f)->_handle) return;
    [_cb retainResource:f];
    VmiaGpuCmdFenceOp cmd = {{VMIA_GPU_CMD_UPDATE_FENCE, sizeof(cmd)}, ((VMIAMetalFence *)f)->_handle, 0, 2, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)waitForFence:(id<MTLFence>)f {
    if (![f isKindOfClass:[VMIAMetalFence class]] || !((VMIAMetalFence *)f)->_handle) return;
    [_cb retainResource:f];
    VmiaGpuCmdFenceOp cmd = {{VMIA_GPU_CMD_WAIT_FENCE, sizeof(cmd)}, ((VMIAMetalFence *)f)->_handle, 0, 2, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)t { (void)t; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)t slice:(NSUInteger)s level:(NSUInteger)l { (void)t; (void)s; (void)l; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)t { (void)t; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)t slice:(NSUInteger)s level:(NSUInteger)l { (void)t; (void)s; (void)l; }
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)s { (void)s; }
- (void)fillBuffer:(id<MTLBuffer>)b range:(NSRange)r value:(uint8_t)v {
    if (![b isKindOfClass:[VMIAMetalBuffer class]]) return;
    [_cb retainResource:b];
    VmiaGpuCmdBlitFillBuf cmd = {{VMIA_GPU_CMD_BLIT_FILL_BUF, sizeof(cmd)}, ((VMIAMetalBuffer *)b)->_handle, v, r.location, r.length};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dso size:(NSUInteger)sz {
    if (![src isKindOfClass:[VMIAMetalBuffer class]] || ![dst isKindOfClass:[VMIAMetalBuffer class]]) return;
    [_cb retainResource:src];
    [_cb retainResource:dst];
    VmiaGpuCmdBlitCopyBuf cmd = {{VMIA_GPU_CMD_BLIT_COPY_BUF_TO_BUF, sizeof(cmd)},
                                 ((VMIAMetalBuffer *)src)->_handle, ((VMIAMetalBuffer *)dst)->_handle, so, dso, sz};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dso {
    if (![src isKindOfClass:[VMIAMetalTexture class]] || ![dst isKindOfClass:[VMIAMetalTexture class]]) return;
    [_cb retainResource:src];
    [_cb retainResource:dst];
    VmiaGpuCmdBlitCopyTex cmd = {{VMIA_GPU_CMD_BLIT_COPY_TEX_TO_TEX, sizeof(cmd)},
                                 ((VMIAMetalTexture *)src)->_handle, ((VMIAMetalTexture *)dst)->_handle,
                                 (uint32_t)so.x, (uint32_t)so.y, (uint32_t)so.z,
                                 (uint32_t)dso.x, (uint32_t)dso.y, (uint32_t)dso.z,
                                 (uint32_t)sz.width, (uint32_t)sz.height, (uint32_t)(sz.depth ? sz.depth : 1),
                                 (uint32_t)sl, (uint32_t)ss, (uint32_t)dl, (uint32_t)ds, 0, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)copyFromTexture:(id<MTLTexture>)src toTexture:(id<MTLTexture>)dst {
    NSUInteger sc = src.arrayLength ? src.arrayLength : 1;
    if (src.textureType == MTLTextureTypeCube || src.textureType == MTLTextureTypeCubeArray) sc *= 6;
    NSUInteger lc = src.mipmapLevelCount ? src.mipmapLevelCount : 1;
    [self copyFromTexture:src sourceSlice:0 sourceLevel:0 toTexture:dst destinationSlice:0 destinationLevel:0 sliceCount:sc levelCount:lc];
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl sliceCount:(NSUInteger)sc levelCount:(NSUInteger)lc {
    if (![src isKindOfClass:[VMIAMetalTexture class]] || ![dst isKindOfClass:[VMIAMetalTexture class]]) return;
    [_cb retainResource:src];
    [_cb retainResource:dst];
    VmiaGpuCmdBlitCopyTex cmd = {{VMIA_GPU_CMD_BLIT_COPY_TEX_TO_TEX, sizeof(cmd)},
                                 ((VMIAMetalTexture *)src)->_handle, ((VMIAMetalTexture *)dst)->_handle,
                                 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                 (uint32_t)sl, (uint32_t)ss, (uint32_t)dl, (uint32_t)ds,
                                 (uint32_t)(sc ? sc : 1), (uint32_t)(lc ? lc : 1)};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)sz toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dso {
    [self copyFromBuffer:src sourceOffset:so sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:sz toTexture:dst destinationSlice:ds destinationLevel:dl destinationOrigin:dso options:MTLBlitOptionNone];
}
- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)so sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi sourceSize:(MTLSize)sz toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)ds destinationLevel:(NSUInteger)dl destinationOrigin:(MTLOrigin)dso options:(MTLBlitOption)opts {
    if (![src isKindOfClass:[VMIAMetalBuffer class]] || ![dst isKindOfClass:[VMIAMetalTexture class]]) return;
    [_cb retainResource:src];
    [_cb retainResource:dst];
    VmiaGpuCmdBlitBufTex cmd = {{VMIA_GPU_CMD_BLIT_COPY_BUF_TO_TEX, sizeof(cmd)},
                                ((VMIAMetalBuffer *)src)->_handle, ((VMIAMetalTexture *)dst)->_handle,
                                so, (uint32_t)bpr, (uint32_t)bpi,
                                (uint32_t)dso.x, (uint32_t)dso.y, (uint32_t)dso.z,
                                (uint32_t)sz.width, (uint32_t)sz.height, (uint32_t)(sz.depth ? sz.depth : 1),
                                (uint32_t)dl, (uint32_t)ds, (uint32_t)opts, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dso destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi {
    [self copyFromTexture:src sourceSlice:ss sourceLevel:sl sourceOrigin:so sourceSize:sz toBuffer:dst destinationOffset:dso destinationBytesPerRow:bpr destinationBytesPerImage:bpi options:MTLBlitOptionNone];
}
- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)ss sourceLevel:(NSUInteger)sl sourceOrigin:(MTLOrigin)so sourceSize:(MTLSize)sz toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)dso destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi options:(MTLBlitOption)opts {
    if (![src isKindOfClass:[VMIAMetalTexture class]] || ![dst isKindOfClass:[VMIAMetalBuffer class]]) return;
    [_cb retainResource:src];
    [_cb retainResource:dst];
    VmiaGpuCmdBlitBufTex cmd = {{VMIA_GPU_CMD_BLIT_COPY_TEX_TO_BUF, sizeof(cmd)},
                                ((VMIAMetalBuffer *)dst)->_handle, ((VMIAMetalTexture *)src)->_handle,
                                dso, (uint32_t)bpr, (uint32_t)bpi,
                                (uint32_t)so.x, (uint32_t)so.y, (uint32_t)so.z,
                                (uint32_t)sz.width, (uint32_t)sz.height, (uint32_t)(sz.depth ? sz.depth : 1),
                                (uint32_t)sl, (uint32_t)ss, (uint32_t)opts, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)generateMipmapsForTexture:(id<MTLTexture>)t {
    if (![t isKindOfClass:[VMIAMetalTexture class]]) return;
    [_cb retainResource:t];
    VmiaGpuCmdHandle cmd = {{VMIA_GPU_CMD_BLIT_GENERATE_MIPMAPS, sizeof(cmd)}, ((VMIAMetalTexture *)t)->_handle, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range {
    if (![icb isKindOfClass:[VMIAMetalIndirectCommandBuffer class]]) return;
    [(VMIAMetalIndirectCommandBuffer *)icb resetWithRange:range];
    [_cb retainResource:icb];
    VmiaGpuCmdCopyIcb cmd = {{VMIA_GPU_CMD_RESET_ICB, sizeof(cmd)}, ((VMIAMetalIndirectCommandBuffer *)icb)->_handle,
                             0, (uint32_t)range.location, (uint32_t)range.length, 0, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)src sourceRange:(NSRange)range destination:(id<MTLIndirectCommandBuffer>)dst destinationIndex:(NSUInteger)dstIdx {
    if (![src isKindOfClass:[VMIAMetalIndirectCommandBuffer class]] || ![dst isKindOfClass:[VMIAMetalIndirectCommandBuffer class]]) return;
    VMIAMetalIndirectCommandBuffer *vs = (VMIAMetalIndirectCommandBuffer *)src;
    VMIAMetalIndirectCommandBuffer *vd = (VMIAMetalIndirectCommandBuffer *)dst;
    for (NSUInteger i = 0; i < range.length && range.location + i < vs->_size && dstIdx + i < vd->_size; ++i) {
        if (vs->_renderCmds) {
            VMIAMetalIndirectRenderCommand *dr = (VMIAMetalIndirectRenderCommand *)[vd indirectRenderCommandAtIndex:dstIdx + i];
            [dr copyFrom:vs->_renderCmds[range.location + i]];
        }
        if (vs->_computeCmds) {
            VMIAMetalIndirectComputeCommand *dc = (VMIAMetalIndirectComputeCommand *)[vd indirectComputeCommandAtIndex:dstIdx + i];
            [dc copyFrom:vs->_computeCmds[range.location + i]];
        }
    }
    [_cb retainResource:src];
    [_cb retainResource:dst];
    VmiaGpuCmdCopyIcb cmd = {{VMIA_GPU_CMD_COPY_ICB, sizeof(cmd)}, vs->_handle,
                             vd->_handle, (uint32_t)range.location,
                             (uint32_t)range.length, (uint32_t)dstIdx, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range {
    if (![icb isKindOfClass:[VMIAMetalIndirectCommandBuffer class]]) return;
    [_cb retainResource:icb];
    VmiaGpuCmdCopyIcb cmd = {{VMIA_GPU_CMD_OPT_ICB, sizeof(cmd)}, ((VMIAMetalIndirectCommandBuffer *)icb)->_handle,
                             0, (uint32_t)range.location, (uint32_t)range.length, 0, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
@end

@implementation VMIAMetalComputeEncoder
- (void)endEncoding {
    VmiaGpuCmdHeader cmd = {VMIA_GPU_CMD_END_COMPUTE, sizeof(cmd)};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
    _cb = nil;
    [super endEncoding];
}
- (void)setComputePipelineState:(id<MTLComputePipelineState>)p {
    if (![p isKindOfClass:[VMIAMetalComputePipelineState class]]) return;
    [_cb retainResource:p];
    VmiaGpuCmdHandle cmd = {{VMIA_GPU_CMD_SET_COMPUTE_PIPELINE, sizeof(cmd)}, ((VMIAMetalComputePipelineState *)p)->_handle, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o atIndex:(NSUInteger)i {
    uint32_t h = 0;
    if (b) {
        if (![b isKindOfClass:[VMIAMetalBuffer class]]) return;
        [_cb retainResource:b];
        h = ((VMIAMetalBuffer *)b)->_handle;
    }
    VmiaGpuCmdBindBuffer cmd = {{VMIA_GPU_CMD_SET_COMPUTE_BUFFER, sizeof(cmd)}, h, (uint32_t)i, o, UINT64_MAX};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)setBuffer:(id<MTLBuffer>)b offset:(NSUInteger)o attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i {
    uint32_t h = 0;
    if (b) {
        if (![b isKindOfClass:[VMIAMetalBuffer class]]) return;
        [_cb retainResource:b];
        h = ((VMIAMetalBuffer *)b)->_handle;
    }
    VmiaGpuCmdBindBuffer cmd = {{VMIA_GPU_CMD_SET_COMPUTE_BUFFER, sizeof(cmd)}, h, (uint32_t)i, o, stride};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)setBuffers:(const id<MTLBuffer> __nullable [__nonnull])buffers offsets:(const NSUInteger [__nonnull])offsets attributeStrides:(const NSUInteger [__nonnull])strides withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setBuffer:buffers[i] offset:offsets[i] attributeStride:strides[i] atIndex:range.location + i];
}
- (void)setBytes:(const void *)b length:(NSUInteger)l atIndex:(NSUInteger)i {
    if (!b || !l) return;
    size_t total = (sizeof(VmiaGpuCmdBindBytes) + l + 7u) & ~7u;
    uint8_t *tmp = calloc(1, total);
    VmiaGpuCmdBindBytes hdr = {{VMIA_GPU_CMD_SET_COMPUTE_BYTES, (uint32_t)total}, (uint32_t)i, (uint32_t)l, UINT64_MAX};
    memcpy(tmp, &hdr, sizeof(hdr));
    memcpy(tmp + sizeof(hdr), b, l);
    [_cb appendCmd:tmp length:total];
    free(tmp);
}
- (void)setBytes:(const void *)b length:(NSUInteger)l attributeStride:(NSUInteger)stride atIndex:(NSUInteger)i {
    if (!b || !l) return;
    size_t total = (sizeof(VmiaGpuCmdBindBytes) + l + 7u) & ~7u;
    uint8_t *tmp = calloc(1, total);
    VmiaGpuCmdBindBytes hdr = {{VMIA_GPU_CMD_SET_COMPUTE_BYTES, (uint32_t)total}, (uint32_t)i, (uint32_t)l, stride};
    memcpy(tmp, &hdr, sizeof(hdr));
    memcpy(tmp + sizeof(hdr), b, l);
    [_cb appendCmd:tmp length:total];
    free(tmp);
}
- (void)setTexture:(id<MTLTexture>)t atIndex:(NSUInteger)i {
    uint32_t h = 0;
    if (t) {
        if (![t isKindOfClass:[VMIAMetalTexture class]]) return;
        [_cb retainResource:t];
        h = ((VMIAMetalTexture *)t)->_handle;
    }
    VmiaGpuCmdBindSlot cmd = {{VMIA_GPU_CMD_SET_COMPUTE_TEXTURE, sizeof(cmd)}, h, (uint32_t)i};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)dispatchThreadgroups:(MTLSize)tg threadsPerThreadgroup:(MTLSize)tptg {
    VmiaGpuCmdDispatch cmd = {{VMIA_GPU_CMD_DISPATCH_THREADGROUPS, sizeof(cmd)},
                             (uint32_t)tg.width, (uint32_t)tg.height, (uint32_t)tg.depth,
                             (uint32_t)tptg.width, (uint32_t)tptg.height, (uint32_t)tptg.depth};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset threadsPerThreadgroup:(MTLSize)tptg {
    if (![indirectBuffer isKindOfClass:[VMIAMetalBuffer class]]) return;
    [_cb retainResource:indirectBuffer];
    VmiaGpuCmdDispatchIndirect cmd = {{VMIA_GPU_CMD_DISPATCH_THREADGROUPS_INDIRECT, sizeof(cmd)},
                                      ((VMIAMetalBuffer *)indirectBuffer)->_handle,
                                      (uint32_t)tptg.width, (uint32_t)tptg.height, (uint32_t)tptg.depth,
                                      indirectBufferOffset};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
VMIA_CATCH_MISSING((_cb && _cb->_vmiaQueue && _cb->_vmiaQueue->_vmiaDevice) ? _cb->_vmiaQueue->_vmiaDevice->_connect : 0)
- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)tptg {
    VmiaGpuCmdDispatch cmd = {{VMIA_GPU_CMD_DISPATCH_THREADS, sizeof(cmd)},
                              (uint32_t)threads.width, (uint32_t)threads.height, (uint32_t)threads.depth,
                              (uint32_t)tptg.width, (uint32_t)tptg.height, (uint32_t)tptg.depth};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)setBuffers:(const id<MTLBuffer> __nullable [__nonnull])buffers offsets:(const NSUInteger [__nonnull])offsets withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setBuffer:buffers[i] offset:offsets[i] atIndex:range.location + i];
}
- (void)setTextures:(const id<MTLTexture> __nullable [__nonnull])textures withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i)
        [self setTexture:textures[i] atIndex:range.location + i];
}
- (void)setBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)idx {
    VmiaGpuCmdBindBuffer cmd = {{VMIA_GPU_CMD_SET_COMPUTE_BUFFER_OFFSET, sizeof(cmd)}, 0, (uint32_t)idx, offset, UINT64_MAX};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)setBufferOffset:(NSUInteger)offset attributeStride:(NSUInteger)stride atIndex:(NSUInteger)idx {
    VmiaGpuCmdBindBuffer cmd = {{VMIA_GPU_CMD_SET_COMPUTE_BUFFER_OFFSET, sizeof(cmd)}, 0, (uint32_t)idx, offset, stride};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)setSamplerState:(id<MTLSamplerState>)s atIndex:(NSUInteger)idx {
    uint32_t h = 0;
    if (s) {
        if (![s isKindOfClass:[VMIAMetalSamplerState class]]) return;
        [_cb retainResource:s];
        h = ((VMIAMetalSamplerState *)s)->_handle;
    }
    VmiaGpuCmdSamplerLod cmd = {{VMIA_GPU_CMD_SET_COMPUTE_SAMPLER, sizeof(cmd)}, h, (uint32_t)idx, 0.0f, 1000.0f, 0u, 0u};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __nullable [__nonnull])s withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        [self setSamplerState:s[i] atIndex:r.location + i];
}
- (void)setSamplerState:(id<MTLSamplerState>)s lodMinClamp:(float)lo lodMaxClamp:(float)hi atIndex:(NSUInteger)idx {
    if (![s isKindOfClass:[VMIAMetalSamplerState class]]) return;
    [_cb retainResource:s];
    VmiaGpuCmdSamplerLod cmd = {{VMIA_GPU_CMD_SET_COMPUTE_SAMPLER, sizeof(cmd)},
                                ((VMIAMetalSamplerState *)s)->_handle, (uint32_t)idx, lo, hi, 1u, 0u};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)setSamplerStates:(const id<MTLSamplerState> __nullable [__nonnull])s lodMinClamps:(const float [__nonnull])lo lodMaxClamps:(const float [__nonnull])hi withRange:(NSRange)r {
    for (NSUInteger i = 0; i < r.length; ++i)
        if (s[i]) [self setSamplerState:s[i] lodMinClamp:lo[i] lodMaxClamp:hi[i] atIndex:r.location + i];
}
- (void)setThreadgroupMemoryLength:(NSUInteger)len atIndex:(NSUInteger)idx {
    VmiaGpuCmdU32Pair cmd = {{VMIA_GPU_CMD_SET_THREADGROUP_MEM, sizeof(cmd)}, (uint32_t)len, (uint32_t)idx};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)setImageblockWidth:(NSUInteger)w height:(NSUInteger)h {
    VmiaGpuCmdU32Pair cmd = {{VMIA_GPU_CMD_SET_IMAGEBLOCK_SIZE, sizeof(cmd)}, (uint32_t)w, (uint32_t)h};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)setStageInRegion:(MTLRegion)region {
    VmiaGpuCmdRegion cmd = {{VMIA_GPU_CMD_SET_STAGE_IN_REGION, sizeof(cmd)},
                            (uint32_t)region.origin.x, (uint32_t)region.origin.y, (uint32_t)region.origin.z,
                            (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)region.size.depth};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)setStageInRegionWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (![indirectBuffer isKindOfClass:[VMIAMetalBuffer class]]) return;
    [_cb retainResource:indirectBuffer];
    VmiaGpuCmdStageInIndirect cmd = {{VMIA_GPU_CMD_SET_STAGE_IN_REGION_INDIRECT, sizeof(cmd)},
                                     ((VMIAMetalBuffer *)indirectBuffer)->_handle, 0, indirectBufferOffset};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)useResource:(id<MTLResource>)r usage:(MTLResourceUsage)u {
    uint32_t kind = 0, h = 0;
    if ([r isKindOfClass:[VMIAMetalBuffer class]]) { kind = VMIA_GPU_OBJ_BUFFER; h = ((VMIAMetalBuffer *)r)->_handle; }
    else if ([r isKindOfClass:[VMIAMetalTexture class]]) { kind = VMIA_GPU_OBJ_TEXTURE; h = ((VMIAMetalTexture *)r)->_handle; }
    if (!h) return;
    [_cb retainResource:r];
    VmiaGpuCmdUseResource cmd = {{VMIA_GPU_CMD_USE_RESOURCE, sizeof(cmd)}, h, kind, (uint32_t)u, 0, 1, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)useResources:(const id<MTLResource> __nonnull [__nonnull])r count:(NSUInteger)c usage:(MTLResourceUsage)u {
    for (NSUInteger i = 0; i < c; ++i) [self useResource:r[i] usage:u];
}
- (void)useHeap:(id<MTLHeap>)h { (void)h; }
- (void)useHeaps:(const id<MTLHeap> __nonnull [__nonnull])h count:(NSUInteger)c { (void)h; (void)c; }
- (void)updateFence:(id<MTLFence>)f {
    if (![f isKindOfClass:[VMIAMetalFence class]] || !((VMIAMetalFence *)f)->_handle) return;
    [_cb retainResource:f];
    VmiaGpuCmdFenceOp cmd = {{VMIA_GPU_CMD_UPDATE_FENCE, sizeof(cmd)}, ((VMIAMetalFence *)f)->_handle, 0, 1, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)waitForFence:(id<MTLFence>)f {
    if (![f isKindOfClass:[VMIAMetalFence class]] || !((VMIAMetalFence *)f)->_handle) return;
    [_cb retainResource:f];
    VmiaGpuCmdFenceOp cmd = {{VMIA_GPU_CMD_WAIT_FENCE, sizeof(cmd)}, ((VMIAMetalFence *)f)->_handle, 0, 1, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)memoryBarrierWithScope:(MTLBarrierScope)s {
    VmiaGpuCmdU32 cmd = {{VMIA_GPU_CMD_COMPUTE_BARRIER, sizeof(cmd)}, (uint32_t)s, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)memoryBarrierWithResources:(const id<MTLResource> __nonnull [__nonnull])r count:(NSUInteger)c {
    (void)r; (void)c;
    [self memoryBarrierWithScope:(MTLBarrierScopeBuffers | MTLBarrierScopeTextures)];
}
- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)t atBufferIndex:(NSUInteger)idx {
    uint32_t h = [t isKindOfClass:[VMIAMetalVisibleFunctionTable class]] ? ((VMIAMetalVisibleFunctionTable *)t)->_handle : 0;
    if (h) [_cb retainResource:t];
    VmiaGpuCmdBindVft cmd = {{VMIA_GPU_CMD_SET_VISIBLE_FUNC_TABLE, sizeof(cmd)}, h, (uint32_t)idx, 2, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range {
    if (![icb isKindOfClass:[VMIAMetalIndirectCommandBuffer class]]) return;
    VMIAMetalIndirectCommandBuffer *vicb = (VMIAMetalIndirectCommandBuffer *)icb;
    [_cb retainResource:icb];
    if (vicb->_computeCmds) {
        NSUInteger end = range.location + range.length;
        if (end > vicb->_size) end = vicb->_size;
        for (NSUInteger idx = range.location; idx < end; ++idx) {
            VMIAMetalIndirectComputeCommand *cc = vicb->_computeCmds[idx];
            if (!cc || cc->_dispatchKind == 0) continue;
            if (!vicb->_inheritPipelineState && cc->_pso) [self setComputePipelineState:cc->_pso];
            if (!vicb->_inheritBuffers) {
                for (NSUInteger bi = 0; bi < 16; ++bi) {
                    if (cc->_bufMask & (1u << bi)) [self setBuffer:cc->_bufs[bi] offset:cc->_offs[bi] atIndex:bi];
                }
            }
            for (NSUInteger ti = 0; ti < 8; ++ti) {
                if (cc->_tgMemMask & (1u << ti)) [self setThreadgroupMemoryLength:cc->_tgMem[ti] atIndex:ti];
            }
            if (cc->_hasBarrier) [self memoryBarrierWithScope:MTLBarrierScopeBuffers];
            if (cc->_dispatchKind == 1) {
                [self dispatchThreadgroups:cc->_grid threadsPerThreadgroup:cc->_tptg];
            } else if (cc->_dispatchKind == 2) {
                [self dispatchThreads:cc->_grid threadsPerThreadgroup:cc->_tptg];
            }
        }
        return;
    }
    VmiaGpuCmdExecIcb cmd = {{VMIA_GPU_CMD_EXEC_ICB, sizeof(cmd)}, vicb->_handle,
                             1, (uint32_t)range.location, (uint32_t)range.length, 0, 0, 0};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb indirectBuffer:(id<MTLBuffer>)ib indirectBufferOffset:(NSUInteger)off {
    if (![icb isKindOfClass:[VMIAMetalIndirectCommandBuffer class]] || ![ib isKindOfClass:[VMIAMetalBuffer class]]) return;
    VMIAMetalIndirectCommandBuffer *vicb = (VMIAMetalIndirectCommandBuffer *)icb;
    VMIAMetalBuffer *vib = (VMIAMetalBuffer *)ib;
    if (vicb->_computeCmds && vib.contents && off + 8 <= vib.length) {
        const uint32_t *rng = (const uint32_t *)((const uint8_t *)vib.contents + off);
        [self executeCommandsInBuffer:icb withRange:NSMakeRange(rng[0], rng[1])];
        return;
    }
    [_cb retainResource:icb];
    [_cb retainResource:ib];
    VmiaGpuCmdExecIcb cmd = {{VMIA_GPU_CMD_EXEC_ICB, sizeof(cmd)}, vicb->_handle,
                             1, 0, 0, vib->_handle, 0, off};
    [_cb appendCmd:&cmd length:sizeof(cmd)];
}
- (void)pushDebugGroup:(NSString *)s { (void)s; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)s { (void)s; }
@end

@implementation VMIAMetalCommandBuffer
VMIA_CATCH_MISSING((_vmiaQueue && _vmiaQueue->_vmiaDevice) ? _vmiaQueue->_vmiaDevice->_connect : 0)
- (void)dealloc {
    if (__atomic_load_n(&_vmiaStatus, __ATOMIC_ACQUIRE) >= MTLCommandBufferStatusCommitted &&
        __atomic_exchange_n(&_vmiaCompletedFired, 1, __ATOMIC_ACQ_REL) == 0) {
        [self didCompleteWithStartTime:0 endTime:0 error:nil];
    }
    free(_cmdBuf);
    _cmdBuf = NULL;
    _cmdLen = 0;
    _cmdCap = 0;
}
- (void)appendCmd:(const void *)bytes length:(size_t)len {
    if (!bytes || !len) return;
    if (_cmdLen + len > _cmdCap) {
        size_t newCap = _cmdCap ? _cmdCap * 2 : 4096;
        while (newCap < _cmdLen + len) newCap *= 2;
        uint8_t *nb = realloc(_cmdBuf, newCap);
        if (!nb) return;
        _cmdBuf = nb;
        _cmdCap = newCap;
    }
    memcpy(_cmdBuf + _cmdLen, bytes, len);
    _cmdLen += len;
}
- (void)retainResource:(id)obj {
    if (!obj) return;
    void *ptr = (__bridge void *)obj;
    uint32_t slot = (uint32_t)(((uintptr_t)ptr >> 4) ^ ((uintptr_t)ptr >> 11)) & 15u;
    if (_retainedSeen[slot] == ptr) return;
    _retainedSeen[slot] = ptr;
    if (!_retainedObjects) _retainedObjects = [NSMutableArray arrayWithCapacity:16];
    [_retainedObjects addObject:obj];
}
- (id<MTLDevice>)device { return (id<MTLDevice>)_vmiaQueue->_vmiaDevice; }
- (id<MTLCommandQueue>)commandQueue { return (id<MTLCommandQueue>)_vmiaQueue; }
- (MTLCommandBufferStatus)status { return __atomic_load_n(&_vmiaStatus, __ATOMIC_ACQUIRE); }
- (void)enqueue {
    if (__atomic_load_n(&_vmiaStatus, __ATOMIC_ACQUIRE) < MTLCommandBufferStatusEnqueued)
        __atomic_store_n(&_vmiaStatus, MTLCommandBufferStatusEnqueued, __ATOMIC_RELEASE);
}
- (void)addCompletedHandler:(MTLCommandBufferHandler)block {
    _hasCompletedHandlers = YES;
    [super addCompletedHandler:block];
}
- (void)vmiaMarkCompleted {
    if (__atomic_exchange_n(&_vmiaCompletedFired, 1, __ATOMIC_ACQ_REL) == 0) {
        __atomic_store_n(&_vmiaStatus, MTLCommandBufferStatusCompleted, __ATOMIC_RELEASE);
        [self didCompleteWithStartTime:0 endTime:0 error:nil];
        _retainedObjects = nil;
        memset(_retainedSeen, 0, sizeof(_retainedSeen));
    }
}
- (void)commit {
    __atomic_store_n(&_vmiaStatus, MTLCommandBufferStatusCommitted, __ATOMIC_RELEASE);
    uint64_t fence = 0;
    VMIAMetalDevice *dev = _vmiaQueue->_vmiaDevice;
    kern_return_t kr = [dev submitCommandBytes:_cmdBuf length:_cmdLen fence:&fence];
    free(_cmdBuf);
    _cmdBuf = NULL;
    _cmdLen = 0;
    _cmdCap = 0;
    if (kr != KERN_SUCCESS) {
        NSString *reason = [NSString stringWithFormat:@"Virtual Metal submission failed (0x%x)", kr];
        NSError *error = [NSError errorWithDomain:MTLCommandBufferErrorDomain code:MTLCommandBufferErrorInternal
                                         userInfo:@{NSLocalizedDescriptionKey: reason,
                                                    NSUnderlyingErrorKey: [NSError errorWithDomain:NSMachErrorDomain
                                                                                              code:kr userInfo:nil]}];
        __atomic_store_n(&_vmiaStatus, MTLCommandBufferStatusError, __ATOMIC_RELEASE);
        [self didScheduleWithStartTime:0 endTime:0 error:error];
        if (__atomic_exchange_n(&_vmiaCompletedFired, 1, __ATOMIC_ACQ_REL) == 0)
            [self didCompleteWithStartTime:0 endTime:0 error:error];
        _retainedObjects = nil;
        memset(_retainedSeen, 0, sizeof(_retainedSeen));
        return;
    }
    _fence = fence;
    __atomic_store_n(&_vmiaStatus, MTLCommandBufferStatusScheduled, __ATOMIC_RELEASE);
    // Note: command buffers that write to a shared IOSurface already waited for GPU
    // completion inside metal_submit() before submitCommandBytes: returned.
    [self didScheduleWithStartTime:0 endTime:0 error:nil];
    if (_hasCompletedHandlers && dev->_completionQueue) {
        dispatch_async(dev->_completionQueue, ^{
            [dev waitFence:fence];
            [self vmiaMarkCompleted];
        });
    } else if (_hasCompletedHandlers) {
        [dev waitFence:fence];
        [self vmiaMarkCompleted];
    } else {
        [self vmiaMarkCompleted];
    }
}
- (void)waitUntilScheduled {
    if (__atomic_load_n(&_vmiaStatus, __ATOMIC_ACQUIRE) < MTLCommandBufferStatusScheduled && _fence)
        [_vmiaQueue->_vmiaDevice waitFence:_fence];
}
- (void)waitUntilCompleted {
    if (__atomic_load_n(&_vmiaStatus, __ATOMIC_ACQUIRE) < MTLCommandBufferStatusCompleted && _fence) {
        [_vmiaQueue->_vmiaDevice waitFence:_fence];
        [self vmiaMarkCompleted];
    }
}
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {
    VmiaGpuCmdBeginRenderPass rp = {0};
    rp.hdr.op = VMIA_GPU_CMD_BEGIN_RENDER_PASS;
    rp.hdr.size = sizeof(rp);
    for (NSUInteger i = 0; i < VMIA_GPU_MAX_COLOR_ATTACHMENTS; ++i) {
        MTLRenderPassColorAttachmentDescriptor *ca = d.colorAttachments[i];
        if (!ca || ![ca.texture isKindOfClass:[VMIAMetalTexture class]]) continue;
        [self retainResource:ca.texture];
        rp.colors[i].texture = ((VMIAMetalTexture *)ca.texture)->_handle;
        rp.colors[i].load_action = (uint32_t)ca.loadAction;
        rp.colors[i].store_action = (uint32_t)ca.storeAction;
        rp.colors[i].level = (uint32_t)ca.level;
        rp.colors[i].slice = (uint32_t)ca.slice;
        rp.colors[i].depth_plane = (uint32_t)ca.depthPlane;
        if ([ca.resolveTexture isKindOfClass:[VMIAMetalTexture class]]) {
            [self retainResource:ca.resolveTexture];
            rp.colors[i].resolve_texture = ((VMIAMetalTexture *)ca.resolveTexture)->_handle;
            rp.colors[i].resolve_level = (uint32_t)ca.resolveLevel;
            rp.colors[i].resolve_slice = (uint32_t)ca.resolveSlice;
            rp.colors[i].resolve_depth_plane = (uint32_t)ca.resolveDepthPlane;
        }
        rp.colors[i].clear_r = ca.clearColor.red;
        rp.colors[i].clear_g = ca.clearColor.green;
        rp.colors[i].clear_b = ca.clearColor.blue;
        rp.colors[i].clear_a = ca.clearColor.alpha;
        rp.color_count = (uint32_t)(i + 1);
    }
    if (d.depthAttachment && [d.depthAttachment.texture isKindOfClass:[VMIAMetalTexture class]]) {
        [self retainResource:d.depthAttachment.texture];
        rp.depth_texture = ((VMIAMetalTexture *)d.depthAttachment.texture)->_handle;
        rp.depth_level = (uint32_t)d.depthAttachment.level;
        rp.depth_slice = (uint32_t)d.depthAttachment.slice;
        rp.depth_load_action = (uint32_t)d.depthAttachment.loadAction;
        rp.depth_store_action = (uint32_t)d.depthAttachment.storeAction;
        rp.clear_depth = d.depthAttachment.clearDepth;
        if ([d.depthAttachment.resolveTexture isKindOfClass:[VMIAMetalTexture class]]) {
            [self retainResource:d.depthAttachment.resolveTexture];
            rp.depth_resolve_texture = ((VMIAMetalTexture *)d.depthAttachment.resolveTexture)->_handle;
            rp.depth_resolve_filter = (uint32_t)d.depthAttachment.depthResolveFilter;
        }
    }
    if (d.stencilAttachment && [d.stencilAttachment.texture isKindOfClass:[VMIAMetalTexture class]]) {
        [self retainResource:d.stencilAttachment.texture];
        rp.stencil_texture = ((VMIAMetalTexture *)d.stencilAttachment.texture)->_handle;
        rp.stencil_level = (uint32_t)d.stencilAttachment.level;
        rp.stencil_slice = (uint32_t)d.stencilAttachment.slice;
        rp.stencil_load_action = (uint32_t)d.stencilAttachment.loadAction;
        rp.stencil_store_action = (uint32_t)d.stencilAttachment.storeAction;
        rp.clear_stencil = d.stencilAttachment.clearStencil;
        if ([d.stencilAttachment.resolveTexture isKindOfClass:[VMIAMetalTexture class]]) {
            [self retainResource:d.stencilAttachment.resolveTexture];
            rp.stencil_resolve_texture = ((VMIAMetalTexture *)d.stencilAttachment.resolveTexture)->_handle;
            rp.stencil_resolve_filter = (uint32_t)d.stencilAttachment.stencilResolveFilter;
        }
    }
    if ([d.visibilityResultBuffer isKindOfClass:[VMIAMetalBuffer class]]) {
        [self retainResource:d.visibilityResultBuffer];
        rp.visibility_result_buffer = ((VMIAMetalBuffer *)d.visibilityResultBuffer)->_handle;
    }
    rp.render_target_width = (uint32_t)d.renderTargetWidth;
    rp.render_target_height = (uint32_t)d.renderTargetHeight;
    rp.render_target_array_length = (uint32_t)d.renderTargetArrayLength;
    rp.default_raster_sample_count = (uint32_t)d.defaultRasterSampleCount;
    rp.tile_width = (uint32_t)d.tileWidth;
    rp.tile_height = (uint32_t)d.tileHeight;
    rp.imageblock_sample_length = (uint32_t)d.imageblockSampleLength;
    rp.threadgroup_memory_length = (uint32_t)d.threadgroupMemoryLength;
    MTLSamplePosition sp[8];
    NSUInteger spc = [d getSamplePositions:NULL count:0];
    if (spc > 0 && spc <= 8) {
        [d getSamplePositions:sp count:spc];
        rp.sample_position_count = (uint32_t)spc;
        for (NSUInteger si = 0; si < spc; ++si) {
            rp.sample_positions[si][0] = sp[si].x;
            rp.sample_positions[si][1] = sp[si].y;
        }
    }
    [self appendCmd:&rp length:sizeof(rp)];
    VMIAMetalRenderEncoder *enc = [[VMIAMetalRenderEncoder alloc] initWithCommandBuffer:(id<MTLCommandBuffer>)self];
    enc->_cb = self;
    return (id<MTLRenderCommandEncoder>)enc;
}
- (id<MTLParallelRenderCommandEncoder>)parallelRenderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d {
    VMIAMetalRenderEncoder *dummy = (VMIAMetalRenderEncoder *)[self renderCommandEncoderWithDescriptor:d];
    if (dummy) {
        dummy->_subStream = [NSMutableData new];
        [dummy endEncoding];
    }
    VMIAMetalParallelRenderEncoder *penc = [[VMIAMetalParallelRenderEncoder alloc] initWithCommandBuffer:(id<MTLCommandBuffer>)self];
    penc->_cb = self;
    return (id<MTLParallelRenderCommandEncoder>)penc;
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoder {
    VMIAMetalBlitEncoder *enc = [[VMIAMetalBlitEncoder alloc] initWithCommandBuffer:(id<MTLCommandBuffer>)self];
    enc->_cb = self;
    return (id<MTLBlitCommandEncoder>)enc;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoder {
    VmiaGpuCmdHeader cmd = {VMIA_GPU_CMD_BEGIN_COMPUTE, sizeof(cmd)};
    [self appendCmd:&cmd length:sizeof(cmd)];
    VMIAMetalComputeEncoder *enc = [[VMIAMetalComputeEncoder alloc] initWithCommandBuffer:(id<MTLCommandBuffer>)self];
    enc->_cb = self;
    return (id<MTLComputeCommandEncoder>)enc;
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDescriptor:(MTLComputePassDescriptor *)d {
    (void)d;
    return [self computeCommandEncoder];
}
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)dispatchType {
    (void)dispatchType;
    return [self computeCommandEncoder];
}
- (id<MTLBlitCommandEncoder>)blitCommandEncoderWithDescriptor:(MTLBlitPassDescriptor *)d {
    (void)d;
    return [self blitCommandEncoder];
}
- (void)encodeSignalEvent:(id<MTLEvent>)event value:(uint64_t)value {
    uint32_t h = 0;
    if ([event isKindOfClass:[VMIAMetalEvent class]]) h = ((VMIAMetalEvent *)event)->_handle;
    else if ([event isKindOfClass:[VMIAMetalSharedEvent class]]) h = ((VMIAMetalSharedEvent *)event)->_handle;
    if (!h) return;
    [self retainResource:event];
    VmiaGpuCmdEventOp cmd = {{VMIA_GPU_CMD_SIGNAL_EVENT, sizeof(cmd)}, h, 0, value};
    [self appendCmd:&cmd length:sizeof(cmd)];
}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value {
    uint32_t h = 0;
    if ([event isKindOfClass:[VMIAMetalEvent class]]) h = ((VMIAMetalEvent *)event)->_handle;
    else if ([event isKindOfClass:[VMIAMetalSharedEvent class]]) h = ((VMIAMetalSharedEvent *)event)->_handle;
    if (!h) return;
    [self retainResource:event];
    VmiaGpuCmdEventOp cmd = {{VMIA_GPU_CMD_WAIT_EVENT, sizeof(cmd)}, h, 0, value};
    [self appendCmd:&cmd length:sizeof(cmd)];
}
- (void)encodeWaitForEvent:(id<MTLEvent>)event value:(uint64_t)value timeout:(unsigned int)timeout {
    (void)timeout;
    [self encodeWaitForEvent:event value:value];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable {
    [self addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
        if (!buffer.error) [drawable present];
    }];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable atTime:(CFTimeInterval)presentationTime {
    [self addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
        if (!buffer.error) [drawable presentAtTime:presentationTime];
    }];
}
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration {
    if (![drawable respondsToSelector:@selector(presentAfterMinimumDuration:)]) {
        [self presentDrawable:drawable];
        return;
    }
    [self addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
        if (!buffer.error) [(id<VMIADurationDrawable>)drawable presentAfterMinimumDuration:duration];
    }];
}
- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (BOOL)isProfilingEnabled { return NO; }
- (void)setProfilingEnabled:(BOOL)enabled { (void)enabled; }
- (NSUInteger)getListIndex { return 0; }
- (void)setListIndex:(NSUInteger)idx { (void)idx; }
// MTLCommandBufferSPI
- (void)addPurgedResource:(id<MTLResource>)resource { (void)resource; }
- (void)addPurgedHeap:(id<MTLHeap>)heap { (void)heap; }
- (NSUInteger)protectionOptions { return 0; }
- (void)setProtectionOptions:(NSUInteger)opts { (void)opts; }
- (void)encodeSignalEventScheduled:(id<MTLEvent>)event value:(uint64_t)value { (void)event; (void)value; }
- (void)setResourceGroups:(const id *)groups count:(NSUInteger)count { (void)groups; (void)count; }
- (void)dropResourceGroups:(const id *)groups count:(NSUInteger)count { (void)groups; (void)count; }
- (void)encodeCacheHintTag:(uint64_t)tag resourceGroups:(const id *)groups count:(NSUInteger)count { (void)tag; (void)groups; (void)count; }
- (void)encodeCacheHintFinalize:(uint64_t)tag resourceGroups:(const id *)groups count:(NSUInteger)count { (void)tag; (void)groups; (void)count; }
- (id<MTLComputeCommandEncoder>)computeCommandEncoderWithDispatchType:(MTLDispatchType)dt substreamCount:(uint32_t)sc {
    (void)dt; (void)sc;
    return [self computeCommandEncoder];
}
@end

@implementation VMIAMetalCommandQueue
VMIA_CATCH_MISSING(_vmiaDevice ? _vmiaDevice->_connect : 0)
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
- (void)setCompletionQueue:(dispatch_queue_t)queue { (void)queue; }
- (dispatch_queue_t)completionQueue { return dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0); }
- (void)setSubmissionQueue:(dispatch_queue_t)queue { (void)queue; }
- (dispatch_queue_t)submissionQueue { return dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0); }
- (BOOL)setGPUPriority:(NSUInteger)priority { (void)priority; return YES; }
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset { (void)priority; (void)offset; return YES; }
- (NSUInteger)getGPUPriority { return 2; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority { (void)priority; return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset { (void)priority; (void)offset; return YES; }
- (NSUInteger)getBackgroundGPUPriority { return 0; }
- (BOOL)isStatEnabled { return NO; }
- (void)setStatEnabled:(BOOL)enabled { (void)enabled; }
- (BOOL)isProfilingEnabled { return NO; }
- (void)setProfilingEnabled:(BOOL)enabled { (void)enabled; }
- (BOOL)skipRender { return NO; }
- (void)setSkipRender:(BOOL)skip { (void)skip; }
- (BOOL)executionEnabled { return YES; }
- (void)setExecutionEnabled:(BOOL)enabled { (void)enabled; }
- (NSUInteger)maxCommandBufferCount { return 64; }
- (NSUInteger)qosLevel { return 2; }
- (BOOL)disableCrossQueueHazardTracking { return NO; }
- (void)finish {}
- (void)insertDebugCaptureBoundary {}
@end

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

@interface VMIAMetalStructMember : MTLStructMember {
@public
    NSString *_name;
    NSUInteger _offset;
    MTLDataType _dataType;
    NSUInteger _argumentIndex;
}
@end
@implementation VMIAMetalStructMember
- (NSString *)name { return _name ?: @""; }
- (NSUInteger)offset { return _offset; }
- (MTLDataType)dataType { return _dataType; }
- (NSUInteger)argumentIndex { return _argumentIndex; }
- (MTLStructType *)structType { return nil; }
- (MTLArrayType *)arrayType { return nil; }
- (MTLTextureReferenceType *)textureReferenceType { return nil; }
- (MTLPointerType *)pointerType { return nil; }
@end

@interface VMIAMetalStructType : MTLStructType {
@public
    NSArray<MTLStructMember *> *_members;
    NSString *_typeName;
}
@end
@implementation VMIAMetalStructType
- (MTLDataType)dataType { return MTLDataTypeStruct; }
- (NSString *)typeName { return _typeName ?: @""; }
- (NSArray<MTLStructMember *> *)members { return _members ?: @[]; }
- (MTLStructMember *)memberByName:(NSString *)name {
    for (MTLStructMember *m in _members) {
        if ([m.name isEqualToString:name]) return m;
    }
    return nil;
}
@end

@interface VMIAMetalType : MTLType {
@public
    MTLDataType _dataType;
}
@end
@implementation VMIAMetalType
- (MTLDataType)dataType { return _dataType; }
- (void)setDataType:(MTLDataType)dt { _dataType = dt; }
- (NSString *)typeName { return @""; }
@end

@interface VMIAMetalArgument : MTLArgument {
@public
    NSString *_name;
    MTLArgumentType _type;
    MTLArgumentAccess _access;
    NSUInteger _index;
    NSUInteger _bufferAlignment;
    NSUInteger _bufferDataSize;
    MTLDataType _bufferDataType;
    VMIAMetalStructType *_bufferStructType;
    MTLTextureType _textureType;
    MTLDataType _textureDataType;
}
@end
@implementation VMIAMetalArgument
- (NSString *)name { return _name ?: @""; }
- (MTLArgumentType)type { return _type; }
- (MTLArgumentAccess)access { return _access; }
- (NSUInteger)index { return (_type == 18 || _type == 29) ? 0 : _index; }
- (BOOL)isActive { return (_type == 18 || _type == 29) ? NO : YES; }
- (BOOL)isUsed { return (_type == 18 || _type == 29) ? NO : YES; }
- (BOOL)isArgument { return (_type == 18 || _type == 29) ? NO : YES; }
- (NSUInteger)arrayLength { return (_type == 18 || _type == 29) ? 0 : 1; }
- (MTLDataType)dataType { return _bufferDataType; }
- (NSUInteger)bufferAlignment { return _bufferAlignment; }
- (NSUInteger)bufferDataSize { return _bufferDataSize; }
- (MTLDataType)bufferDataType { return _bufferDataType; }
- (MTLStructType *)bufferStructType { return _bufferStructType; }
- (MTLPointerType *)bufferPointerType { return nil; }
- (MTLTextureType)textureType { return _textureType; }
- (MTLDataType)textureDataType { return _textureDataType; }
- (BOOL)isDepthTexture { return NO; }
- (NSUInteger)threadgroupMemoryAlignment { return 0; }
- (NSUInteger)threadgroupMemoryDataSize { return 0; }
- (MTLType *)typeInfo {
    if (_bufferStructType) return _bufferStructType;
    VMIAMetalType *t = [VMIAMetalType new];
    t->_dataType = _bufferDataType;
    return t;
}
- (MTLType *)dataTypeDescription { return [self typeInfo]; }
@end

@interface VMIAMetalRenderPipelineReflection : MTLRenderPipelineReflection {
@public
    NSArray<MTLArgument *> *_vertexArguments;
    NSArray<MTLArgument *> *_fragmentArguments;
    NSArray<MTLArgument *> *_tileArguments;
}
@end
@implementation VMIAMetalRenderPipelineReflection
- (NSArray<MTLArgument *> *)vertexArguments { return _vertexArguments ?: @[]; }
- (NSArray<MTLArgument *> *)fragmentArguments { return _fragmentArguments ?: @[]; }
- (NSArray<MTLArgument *> *)tileArguments { return _tileArguments ?: @[]; }
- (NSArray<id<MTLBinding>> *)vertexBindings { return (NSArray<id<MTLBinding>> *)(_vertexArguments ?: @[]); }
- (NSArray<id<MTLBinding>> *)fragmentBindings { return (NSArray<id<MTLBinding>> *)(_fragmentArguments ?: @[]); }
- (NSArray<id<MTLBinding>> *)tileBindings { return (NSArray<id<MTLBinding>> *)(_tileArguments ?: @[]); }
@end

static NSArray<MTLArgument *> *vmia_query_func_reflection_ex(io_connect_t connect, id<MTLFunction> fnObj, MTLDataType *outRetType) {
    if (outRetType) *outRetType = MTLDataTypeNone;
    if (!connect || ![fnObj isKindOfClass:[VMIAMetalFunction class]]) return @[];
    VMIAMetalFunction *fn = (VMIAMetalFunction *)fnObj;
    if (!fn->_handle) return @[];
    size_t outSz = 65536;
    uint8_t *buf = (uint8_t *)malloc(outSz);
    if (!buf) return @[];
    uint64_t inS[1] = {fn->_handle};
    NSMutableArray<MTLArgument *> *args = [NSMutableArray array];
    if (IOConnectCallMethod(connect, VMIA_GPU_OP_GET_FUNC_REFLECTION,
                            inS, 1, NULL, 0, NULL, NULL, buf, &outSz) == KERN_SUCCESS && outSz >= 4) {
        uint32_t hdr = 0;
        memcpy(&hdr, buf, 4);
        uint32_t cnt = hdr & 0xFFFFu;
        if (outRetType) *outRetType = (MTLDataType)((hdr >> 16) & 0xFFFFu);
        size_t pos = 4;
        for (uint32_t i = 0; i < cnt && pos + sizeof(VmiaGpuReflArg) <= outSz; ++i) {
            VmiaGpuReflArg ra;
            memcpy(&ra, buf + pos, sizeof(ra));
            pos += sizeof(ra);
            VMIAMetalArgument *arg = [VMIAMetalArgument new];
            arg->_name = [NSString stringWithUTF8String:ra.name];
            arg->_type = (MTLArgumentType)ra.kind;
            arg->_index = (NSUInteger)ra.index;
            arg->_access = (MTLArgumentAccess)ra.access;
            arg->_bufferAlignment = (NSUInteger)(ra.align ? ra.align : 4u);
            arg->_bufferDataSize = (NSUInteger)ra.data_size;
            arg->_bufferDataType = (MTLDataType)ra.data_type;
            arg->_textureType = (MTLTextureType)ra.tex_type;
            arg->_textureDataType = (MTLDataType)ra.tex_data_type;
            if (ra.member_count > 0 && pos + (size_t)ra.member_count * sizeof(VmiaGpuReflMember) <= outSz) {
                NSMutableArray<MTLStructMember *> *mems = [NSMutableArray arrayWithCapacity:ra.member_count];
                for (uint32_t m = 0; m < ra.member_count; ++m) {
                    VmiaGpuReflMember rm;
                    memcpy(&rm, buf + pos, sizeof(rm));
                    pos += sizeof(rm);
                    VMIAMetalStructMember *sm = [VMIAMetalStructMember new];
                    sm->_name = [NSString stringWithUTF8String:rm.name];
                    sm->_offset = (NSUInteger)rm.offset;
                    sm->_dataType = (MTLDataType)rm.data_type;
                    [mems addObject:sm];
                }
                VMIAMetalStructType *st = [VMIAMetalStructType new];
                st->_members = mems;
                if (ra.struct_name[0]) st->_typeName = [NSString stringWithUTF8String:ra.struct_name];
                arg->_bufferStructType = st;
            } else if (ra.member_count > 0) {
                break;
            }
            [args addObject:arg];
        }
    }
    free(buf);
    return args;
}

static NSArray<MTLArgument *> *vmia_query_func_reflection(io_connect_t connect, id<MTLFunction> fnObj) {
    return vmia_query_func_reflection_ex(connect, fnObj, NULL);
}

#pragma clang diagnostic pop

@implementation VMIAMetalDevice

static void vmia_adopt_protocol(const char *className, const char *protocolName) {
    Class cls = objc_getClass(className);
    Protocol *proto = objc_getProtocol(protocolName);
    if (cls && proto && !class_conformsToProtocol(cls, proto)) class_addProtocol(cls, proto);
}

static void vmia_adopt_metal_protocols(void) {
    vmia_adopt_protocol("VMIAMetalDevice", "MTLDeviceSPI");
    vmia_adopt_protocol("VMIAMetalResource", "MTLResourceSPI");
    vmia_adopt_protocol("VMIAMetalBuffer", "MTLBufferSPI");
    vmia_adopt_protocol("VMIAMetalTexture", "MTLTextureSPI");
    vmia_adopt_protocol("VMIAMetalTexture", "MTLTextureImplementation");
    vmia_adopt_protocol("VMIAMetalLibrary", "MTLLibrarySPI");
    vmia_adopt_protocol("VMIAMetalFunction", "MTLFunctionSPI");
    vmia_adopt_protocol("VMIAMetalFunction", "MTLFunctionImplementation");
    vmia_adopt_protocol("VMIAMetalHeap", "MTLHeapSPI");
    vmia_adopt_protocol("VMIAMetalCommandQueue", "MTLCommandQueueSPI");
    vmia_adopt_protocol("VMIAMetalCommandBuffer", "MTLCommandBufferSPI");
    vmia_adopt_protocol("VMIAMetalRenderCommandEncoder", "MTLRenderCommandEncoderSPI");
    vmia_adopt_protocol("VMIAMetalComputeCommandEncoder", "MTLComputeCommandEncoderSPI");
    vmia_adopt_protocol("VMIAMetalBlitCommandEncoder", "MTLBlitCommandEncoderSPI");
}

+ (void)load {
    vmia_adopt_metal_protocols();
}

- (instancetype)initWithAcceleratorPort:(io_service_t)port {
    self = [super init];
    if (!self) return nil;
    _acceleratorPort = port;
    _connect = MACH_PORT_NULL;
    kern_return_t kr = IOServiceOpen(port, mach_task_self(), 0, &_connect);
    if (kr != KERN_SUCCESS || !_connect) {
        fprintf(stderr, "[VMIAMetal] IOAccelVMIA open failed: 0x%x\n", kr);
        return nil;
    }
    size_t capsSize = sizeof(_caps);
    kr = IOConnectCallStructMethod(_connect, VMIA_GPU_OP_GET_CAPS, NULL, 0, &_caps, &capsSize);
    if (kr != KERN_SUCCESS || capsSize != sizeof(_caps) || _caps.protocol_version != VMIA_GPU_PROTOCOL_VERSION) {
        fprintf(stderr, "[VMIAMetal] capability query failed: 0x%x, %zu bytes, version %u\n",
                kr, capsSize, _caps.protocol_version);
        IOServiceClose(_connect);
        _connect = MACH_PORT_NULL;
        return nil;
    }
    _caps.name[sizeof(_caps.name) - 1] = '\0';
    _name = [NSString stringWithUTF8String:_caps.name];
    if (!_name.length || ![_name containsString:@"Apple"])
        _name = @"Apple VMIA Virtual GPU";
    uint64_t entryID = 0;
    if (IORegistryEntryGetRegistryEntryID(port, &entryID) == KERN_SUCCESS && entryID != 0)
        _caps.registry_id = entryID;
    _completionQueue = dispatch_queue_create("vmia.metal.completion", DISPATCH_QUEUE_SERIAL);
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
#if TARGET_OS_SIMULATOR
    if (_acceleratorPort) IOObjectRelease(_acceleratorPort);
#endif
}

- (void)destroyHandle:(uint32_t)handle {
    if (!_connect || !handle) return;
    uint64_t s = handle;
    IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_DESTROY_OBJECT, &s, 1, NULL, NULL);
}

- (kern_return_t)submitCommandBytes:(const void *)bytes length:(size_t)len fence:(uint64_t *)fence {
    if (!_connect) return KERN_INVALID_CAPABILITY;
    uint64_t inS[2] = {(uint64_t)(uintptr_t)bytes, len};
    uint32_t outCount = 1;
    kern_return_t kr = IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_SUBMIT, inS, 2, fence, &outCount);
    if (kr != KERN_SUCCESS) return kr;
    // The virtual accelerator allocates fences starting at one.
    return outCount == 1 && *fence ? KERN_SUCCESS : KERN_FAILURE;
}

- (kern_return_t)waitFence:(uint64_t)fence {
    if (!_connect) return KERN_INVALID_CAPABILITY;
    if (!fence) return KERN_INVALID_ARGUMENT;
    return IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_WAIT_FENCE, &fence, 1, NULL, NULL);
}

- (void)_setAcceleratorService:(id)service { _acceleratorService = service; }
- (id)_acceleratorService { return _acceleratorService; }
- (io_service_t)acceleratorPort { return _acceleratorPort; }
- (unsigned long long)featureProfile { return 8; }
- (NSString *)name { return _name ?: @"Apple VMIA Virtual GPU"; }
- (uint64_t)registryID { return _caps.registry_id ? _caps.registry_id : 0x100000100ull; }
- (id)_deviceWrapper { return self; }
- (BOOL)hasUnifiedMemory { return (_caps.flags & 2u) != 0; }
- (BOOL)isLowPower { return YES; }
- (BOOL)isHeadless { return NO; }
- (BOOL)isRemovable { return NO; }
- (uint64_t)recommendedMaxWorkingSetSize { return _caps.recommended_max_working_set_size; }
- (NSUInteger)maxBufferLength { return (NSUInteger)_caps.max_buffer_length; }
- (MTLSize)maxThreadsPerThreadgroup { return MTLSizeMake(_caps.max_threads_per_threadgroup, 1, 1); }
- (BOOL)supportsFamily:(MTLGPUFamily)family {
    BOOL has_apple_tbdr = (_caps.flags & 0x10u) == 0;
    if (has_apple_tbdr && family >= MTLGPUFamilyApple1 && family <= MTLGPUFamilyApple7) return YES;
    // Desktop Vulkan backends still support baseline Apple1..Apple3 capabilities (incl. sRGB shader writes
    // needed by MPSImageUnaryKernel and Metal renderer capability checks), while withholding Apple4+ TBDR
    // tile-shader / programmable-blending families.
    if (family >= MTLGPUFamilyApple1 && family <= MTLGPUFamilyApple3) return YES;
    return family == MTLGPUFamilyMac1 || family == MTLGPUFamilyMac2 ||
           (family >= MTLGPUFamilyCommon1 && family <= MTLGPUFamilyCommon3) ||
           family == MTLGPUFamilyMetal3;
}
- (BOOL)supportsFeatureSet:(MTLFeatureSet)fs {
    BOOL has_apple_tbdr = (_caps.flags & 0x10u) == 0;
    if (!has_apple_tbdr && (NSUInteger)fs < 10000u) return NO;
    return YES;
}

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
    size_t aligned = align_page(length);
    // Prefer zero-copy shared memory allocated by the clean host GPU server (guest_addr = 0).
    uint64_t inS[3] = {aligned, options, 0};
    uint64_t outS[2] = {0, 0};
    uint32_t outC = 2;
    if (IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_CREATE_BUFFER, inS, 3, outS, &outC) == KERN_SUCCESS &&
        outC >= 2 && outS[0] != 0 && outS[1] != 0) {
        VMIAMetalBuffer *buf = [VMIAMetalBuffer new];
        buf->_device = self;
        buf->_handle = (uint32_t)outS[0];
        buf->_bytes = (void *)(uintptr_t)outS[1];
        buf->_length = length;
        buf->_options = options;
        buf->_ownsBytes = NO;
        buf->_isMmap = YES;
        buf->_mappedSize = aligned;
        return (id<MTLBuffer>)buf;
    }
    void *mem = NULL;
    if (posix_memalign(&mem, (size_t)getpagesize(), aligned) != 0 || !mem) return nil;
    memset(mem, 0, aligned);
    inS[2] = (uint64_t)(uintptr_t)mem;
    uint64_t handle = 0;
    outC = 1;
    if (IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_CREATE_BUFFER, inS, 3, &handle, &outC) != KERN_SUCCESS || !handle) {
        free(mem);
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
    uint64_t inS[3] = {length, options, (uint64_t)(uintptr_t)pointer};
    uint64_t handle = 0;
    uint32_t outC = 1;
    if (IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_CREATE_BUFFER, inS, 3, &handle, &outC) != KERN_SUCCESS || !handle)
        return nil;
    VMIAMetalBuffer *buf = [VMIAMetalBuffer new];
    buf->_device = self;
    buf->_handle = (uint32_t)handle;
    buf->_bytes = pointer;
    buf->_length = length;
    buf->_options = options;
    buf->_ownsBytes = NO;
    buf->_deallocator = [deallocator copy];
    return (id<MTLBuffer>)buf;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc {
    if (!desc) return nil;
    size_t bpr = (desc.width * 4 + 255u) & ~255u;
    size_t psize = align_page(bpr * (desc.height ? desc.height : 1));
    void *pixels = NULL;
    if (posix_memalign(&pixels, (size_t)getpagesize(), psize) != 0 || !pixels) return nil;
    memset(pixels, 0, psize);
    VmiaGpuTextureDesc td = {
        .texture_type = (uint32_t)desc.textureType,
        .pixel_format = (uint32_t)desc.pixelFormat,
        .width = (uint32_t)desc.width,
        .height = (uint32_t)desc.height,
        .depth = (uint32_t)desc.depth,
        .mipmap_level_count = (uint32_t)desc.mipmapLevelCount,
        .sample_count = (uint32_t)desc.sampleCount,
        .array_length = (uint32_t)desc.arrayLength,
        .usage = (uint32_t)desc.usage,
        .storage_mode = (uint32_t)desc.storageMode,
        .bytes_per_row = (uint32_t)bpr,
        .has_surface = 0,
        .guest_pixels_addr = (uint64_t)(uintptr_t)pixels,
        .pixels_size = psize,
    };
    vmia_fill_swizzle(&td, desc);
    uint64_t handle = 0;
    uint32_t outC = 1;
    if (IOConnectCallMethod(_connect, VMIA_GPU_OP_CREATE_TEXTURE, NULL, 0, &td, sizeof(td), &handle, &outC, NULL, NULL) != KERN_SUCCESS || !handle) {
        free(pixels);
        return nil;
    }
    VMIAMetalTexture *tex = [VMIAMetalTexture new];
    tex->_device = self;
    tex->_handle = (uint32_t)handle;
    tex->_desc = [desc copy];
    tex->_bytesPerRow = bpr;
    tex->_pixels = pixels;
    if ((desc.usage & MTLTextureUsageRenderTarget) && desc.width >= 128 && desc.height >= 128 &&
        (desc.pixelFormat == MTLPixelFormatBGRA8Unorm || desc.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB)) {
        Class bridgeCls = NSClassFromString(@"VMIACompositorBridge");
        if (bridgeCls) {
            SEL sel = NSSelectorFromString(@"noteMetalPixels:width:height:bpr:");
            if ([bridgeCls respondsToSelector:sel]) {
                ((void (*)(id, SEL, NSUInteger, NSUInteger, NSUInteger, NSUInteger))objc_msgSend)(
                    bridgeCls, sel, (NSUInteger)(uintptr_t)pixels, desc.width, desc.height, bpr);
            }
        }
    }
    tex->_pixelsSize = psize;
    return (id<MTLTexture>)tex;
}

- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)desc iosurface:(IOSurfaceRef)iosurface plane:(NSUInteger)plane {
    if (!desc || !iosurface) return nil;
    size_t planeCount = IOSurfaceGetPlaneCount(iosurface);
    void *surfBase = IOSurfaceGetBaseAddress(iosurface);
    void *base = IOSurfaceGetBaseAddressOfPlane(iosurface, plane);
    size_t bpr = IOSurfaceGetBytesPerRowOfPlane(iosurface, plane);
    size_t psize = IOSurfaceGetAllocSize(iosurface);
    size_t page = (size_t)getpagesize();
    uint32_t fmt = (uint32_t)desc.pixelFormat;
    BOOL isPlanarFmt = (fmt >= 500u && fmt < 550u) || fmt == 560u;
#if TARGET_OS_SIMULATOR
    // Simulator's local IOSurface implementation allocates anonymous pages.
    // Turn the entire plane into a live shared mapping before the broker
    // imports it. The mapping keeps the object alive after the port is gone.
    if (!plane && !planeCount &&
        base && base == surfBase && !((uintptr_t)base % page) &&
        psize && !(psize % page) && psize <= 64u * 1024 * 1024 && bpr && desc.height <= psize / bpr &&
        desc.textureType == MTLTextureType2D && desc.width <= IOSurfaceGetWidth(iosurface) &&
        desc.height <= IOSurfaceGetHeight(iosurface)) {
        memory_object_size_t span = psize;
        mach_port_t entry = MACH_PORT_NULL;
        if (mach_make_memory_entry_64(mach_task_self(), &span, (memory_object_offset_t)base,
                                      VM_PROT_READ | VM_PROT_WRITE, &entry, MACH_PORT_NULL) != KERN_SUCCESS)
            return nil;
        mach_port_deallocate(mach_task_self(), entry);
    }
#endif
    uint32_t copyPlanes = (isPlanarFmt && planeCount <= 4) ? (uint32_t)planeCount : 0u;
    void *guestAddr = (copyPlanes >= 2 && plane == 0 && surfBase) ? surfBase : base;
    size_t spanSize = psize;
    if (!isPlanarFmt && planeCount >= 2 && surfBase && base) {
        uintptr_t sbase = (uintptr_t)surfBase;
        uintptr_t pbase = (uintptr_t)base;
        size_t poff = (pbase >= sbase) ? (size_t)(pbase - sbase) : 0;
        size_t rem = (poff < psize) ? (psize - poff) : psize;
        size_t planeBytes = bpr * desc.height;
        size_t aligned = (planeBytes + page - 1) & ~(page - 1);
        spanSize = (aligned && aligned <= rem) ? aligned : rem;
    }
    VmiaGpuTextureDesc td = {
        .texture_type = (uint32_t)desc.textureType,
        .pixel_format = fmt,
        .width = (uint32_t)desc.width,
        .height = (uint32_t)desc.height,
        .depth = (uint32_t)desc.depth,
        .mipmap_level_count = (uint32_t)desc.mipmapLevelCount,
        .sample_count = (uint32_t)desc.sampleCount,
        .array_length = (uint32_t)desc.arrayLength,
        .usage = (uint32_t)desc.usage,
        .storage_mode = (uint32_t)desc.storageMode,
        .bytes_per_row = (uint32_t)bpr,
        .has_surface = 1,
        .guest_pixels_addr = (uint64_t)(uintptr_t)guestAddr,
        .pixels_size = spanSize,
        .surface_pixel_format = (uint32_t)IOSurfaceGetPixelFormat(iosurface),
        .surface_plane = (uint32_t)plane,
        .plane_count = copyPlanes,
    };
    if (copyPlanes && surfBase) {
        for (uint32_t p = 0; p < copyPlanes; ++p) {
            uintptr_t pbase = (uintptr_t)IOSurfaceGetBaseAddressOfPlane(iosurface, p);
            uintptr_t sbase = (uintptr_t)surfBase;
            uint32_t pbpr = (uint32_t)IOSurfaceGetBytesPerRowOfPlane(iosurface, p);
            uint32_t ph = (uint32_t)IOSurfaceGetHeightOfPlane(iosurface, p);
            uint64_t poff = pbase >= sbase ? (uint64_t)(pbase - sbase) : 0;
            uint64_t psz = (uint64_t)pbpr * ph;
            if (poff + psz > psize) psz = poff < psize ? (psize - poff) : 0;
            td.planes[p] = (VmiaGpuSurfacePlane){
                .width = (uint32_t)IOSurfaceGetWidthOfPlane(iosurface, p),
                .height = ph,
                .bytes_per_element = (uint32_t)IOSurfaceGetBytesPerElementOfPlane(iosurface, p),
                .bytes_per_row = pbpr,
                .offset = poff,
                .size = psz,
            };
        }
    }
    vmia_fill_swizzle(&td, desc);
    uint64_t handle = 0;
    uint32_t outC = 1;
    if (IOConnectCallMethod(_connect, VMIA_GPU_OP_CREATE_TEXTURE, NULL, 0, &td, sizeof(td), &handle, &outC, NULL, NULL) != KERN_SUCCESS || !handle)
        return nil;
    VMIAMetalTexture *tex = [VMIAMetalTexture new];
    tex->_device = self;
    tex->_handle = (uint32_t)handle;
    tex->_desc = [desc copy];
    tex->_surface = (IOSurfaceRef)CFRetain(iosurface);
    tex->_plane = plane;
    tex->_bytesPerRow = bpr;
    tex->_pixelsSize = psize;
    if ((desc.usage & MTLTextureUsageRenderTarget) && plane == 0) {
        Class bridgeCls = NSClassFromString(@"VMIACompositorBridge");
        if (bridgeCls) {
            SEL sel = NSSelectorFromString(@"noteMetalSurface:");
            if ([bridgeCls respondsToSelector:sel]) {
                ((void (*)(id, SEL, id))objc_msgSend)(bridgeCls, sel, (__bridge id)iosurface);
            }
        }
    }
    return (id<MTLTexture>)tex;
}

// In-process MSL -> AIR (.metallib) compilation via Apple's MTLCompiler.framework.
// Used when the host GPU backend (e.g. Linux Vulkan) requires compiled AIR bitcode instead of raw MSL source.
typedef void *(*VmiaMTLCodeGenCreateFn)(const char *);
typedef void (*VmiaMTLCodeGenBuildReqFn)(void *svc, int pluginHandle, uint32_t reqType, const void *data, size_t size,
                                         void (^cb)(uint32_t status, const void *outData, size_t outSize, const char *err));

static NSData *vmia_compile_msl_in_process(NSData *sourceUtf8, uint32_t langVer, BOOL fastMath, NSString *extraArgs, NSString **outErrMsg) {
    if (!sourceUtf8 || sourceUtf8.length == 0) return nil;
    static pthread_mutex_t s_mu = PTHREAD_MUTEX_INITIALIZER;
    static int s_init = 0;
    static VmiaMTLCodeGenBuildReqFn s_build = NULL;
    static void *s_svc = NULL;

    pthread_mutex_lock(&s_mu);
    if (!s_init) {
        s_init = 1;
        void *h = dlopen("/System/Library/PrivateFrameworks/MTLCompiler.framework/MTLCompiler", RTLD_NOW);
        if (h) {
            VmiaMTLCodeGenCreateFn fnCreate = (VmiaMTLCodeGenCreateFn)dlsym(h, "MTLCodeGenServiceCreate");
            VmiaMTLCodeGenBuildReqFn fnBuild = (VmiaMTLCodeGenBuildReqFn)dlsym(h, "MTLCodeGenServiceBuildRequest");
            if (fnCreate && fnBuild) {
                s_svc = fnCreate("vmia");
                if (s_svc) s_build = fnBuild;
            }
        }
    }
    if (!s_svc || !s_build) {
        pthread_mutex_unlock(&s_mu);
        if (outErrMsg) *outErrMsg = @"MTLCompiler.framework unavailable";
        return nil;
    }

    char optsBuf[512];
    const char *mathFlags = fastMath ? "-fmetal-math-mode=fast -fmetal-math-fp32-functions=fast"
                                     : "-fmetal-math-mode=safe";
    const char *extra = (extraArgs && extraArgs.length > 0) ? extraArgs.UTF8String : "";
    if (langVer != 0) {
        unsigned maj = (langVer >> 16) & 0xFFFFu;
        unsigned min = langVer & 0xFFFFu;
        const char *stdPrefix = (maj < 3u) ? "macos-metal" : "metal";
        snprintf(optsBuf, sizeof(optsBuf), "%s -std=%s%u.%u %s --driver-mode=metal -x metal ", mathFlags, stdPrefix, maj, min, extra);
    } else {
        snprintf(optsBuf, sizeof(optsBuf), "%s -std=metal3.1 %s --driver-mode=metal -x metal ", mathFlags, extra);
    }

    uint64_t slen = (uint64_t)sourceUtf8.length + 1ull;
    uint64_t olen = (uint64_t)strlen(optsBuf) + 1ull;
    uint64_t slenAligned = (slen + 3ull) & ~3ull;
    size_t total = (size_t)(16ull + slenAligned + olen);
    uint8_t *reqBuf = (uint8_t *)calloc(1, total);
    if (!reqBuf) {
        pthread_mutex_unlock(&s_mu);
        return nil;
    }
    memcpy(reqBuf, &slen, 8);
    memcpy(reqBuf + 8, &olen, 8);
    memcpy(reqBuf + 16, sourceUtf8.bytes, sourceUtf8.length);
    memcpy(reqBuf + 16 + slenAligned, optsBuf, (size_t)olen);

    __block NSData *mtlbData = nil;
    __block NSString *errStr = nil;
    // pluginHandle = -1 (frontend-only AIR output), requestType = 13 (compile MSL source to metallib)
    s_build(s_svc, -1, 13u, reqBuf, total, ^(uint32_t status, const void *outData, size_t outSize, const char *err) {
        if (status == 0 && outData && outSize >= 16) {
            const uint8_t *b = (const uint8_t *)outData;
            size_t mtlbOff = 0;
            uint32_t hdrOff = 0, diagLen = 0;
            memcpy(&hdrOff, b + 8, 4);
            memcpy(&diagLen, b + 12, 4);
            size_t cand = (size_t)hdrOff + (size_t)diagLen;
            if (cand + 4u <= outSize && memcmp(b + cand, "MTLB", 4) == 0) {
                mtlbOff = cand;
            } else {
                for (size_t i = 0; i + 4u <= outSize; ++i) {
                    if (b[i] == 'M' && b[i + 1] == 'T' && b[i + 2] == 'L' && b[i + 3] == 'B') {
                        mtlbOff = i;
                        break;
                    }
                }
            }
            if (mtlbOff > 0 && mtlbOff < outSize) {
                mtlbData = [NSData dataWithBytes:(b + mtlbOff) length:(outSize - mtlbOff)];
            }
        } else if (err && err[0]) {
            errStr = [NSString stringWithUTF8String:err];
        }
    });
    free(reqBuf);
    pthread_mutex_unlock(&s_mu);

    if (outErrMsg && errStr) *outErrMsg = errStr;
    return mtlbData;
}

- (id<MTLLibrary>)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options error:(NSError **)error {
    if (!source) return nil;
    NSString *effectiveSource = source;
    if (options && options.preprocessorMacros.count > 0) {
        NSMutableString *prefix = [NSMutableString string];
        [options.preprocessorMacros enumerateKeysAndObjectsUsingBlock:^(NSString *key, NSObject *val, BOOL *stop) {
            (void)stop;
            if (key.length == 0) return;
            if ([val isKindOfClass:[NSString class]] && ((NSString *)val).length == 0)
                [prefix appendFormat:@"#define %@\n", key];
            else
                [prefix appendFormat:@"#define %@ %@\n", key, val];
        }];
        [prefix appendString:source];
        effectiveSource = prefix;
    }
    if ([effectiveSource containsString:@"#define CIKERNELMETALLIB_H"]) {
        effectiveSource = [effectiveSource stringByReplacingOccurrencesOfString:@"#include \"CIKernelMetalLib.h\""
                                                                     withString:@"/* CIKernelMetalLib.h inlined above */"];
        effectiveSource = [effectiveSource stringByReplacingOccurrencesOfString:@"#include \"CIKernelMetalLibPrivate.h\""
                                                                     withString:@"/* CIKernelMetalLibPrivate.h inlined above */"];
    }
    NSData *utf8 = [effectiveSource dataUsingEncoding:NSUTF8StringEncoding];
    uint32_t langVer = options ? (uint32_t)options.languageVersion : 0;
    uint32_t cflags = 0;
    BOOL fastMath = YES;
    if (options) {
        fastMath = options.fastMathEnabled;
        cflags = 1u | (fastMath ? 2u : 0u);
    }
    uint64_t inS[5] = {(uint64_t)(uintptr_t)utf8.bytes, utf8.length, 1, langVer, cflags};
    uint64_t handle = 0;
    uint32_t outC = 1;
    if (IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_CREATE_LIBRARY, inS, 5, &handle, &outC) != KERN_SUCCESS || !handle) {
        // Fallback: compile MSL -> AIR (.metallib) in-process via MTLCompiler.framework.
        NSMutableString *extraArgs = [NSMutableString string];
        if (options) {
            SEL selAdd = sel_registerName("additionalCompilerArguments");
            if ([options respondsToSelector:selAdd]) {
                NSString *aa = ((NSString *(*)(id, SEL))objc_msgSend)(options, selAdd);
                if ([aa isKindOfClass:[NSString class]] && aa.length > 0) {
                    [extraArgs appendString:aa];
                }
            }
        }
        if ([effectiveSource containsString:@"#define CIKERNELMETALLIB_H"] &&
            ![extraArgs containsString:@"-fcikernel"]) {
            if (extraArgs.length > 0) [extraArgs appendString:@" "];
            [extraArgs appendString:@"-fcikernel"];
        }
        NSString *compileErr = nil;
        NSData *mtlb = vmia_compile_msl_in_process(utf8, langVer, fastMath, extraArgs, &compileErr);
        if (mtlb && mtlb.length >= 0x58) {
            uint64_t inBin[3] = {(uint64_t)(uintptr_t)mtlb.bytes, mtlb.length, 0};
            handle = 0;
            outC = 1;
            if (IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_CREATE_LIBRARY, inBin, 3, &handle, &outC) == KERN_SUCCESS && handle) {
                VMIAMetalLibrary *lib = [VMIAMetalLibrary new];
                lib->_device = self;
                lib->_handle = (uint32_t)handle;
                lib->_mtlbData = mtlb;
                return (id<MTLLibrary>)lib;
            }
        }
        if (error) {
            NSDictionary *ui = compileErr ? @{NSLocalizedDescriptionKey: compileErr} : nil;
            *error = [NSError errorWithDomain:@"MTLLibraryErrorDomain" code:3 userInfo:ui];
        }
        return nil;
    }
    VMIAMetalLibrary *lib = [VMIAMetalLibrary new];
    lib->_device = self;
    lib->_handle = (uint32_t)handle;
    return (id<MTLLibrary>)lib;
}

- (void)newLibraryWithSource:(NSString *)source options:(MTLCompileOptions *)options completionHandler:(MTLNewLibraryCompletionHandler)completionHandler {
    if (!completionHandler) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSError *err = nil;
        id<MTLLibrary> lib = [self newLibraryWithSource:source options:options error:&err];
        completionHandler(lib, err);
    });
}

- (id<MTLLibrary>)newLibraryWithData:(dispatch_data_t)data error:(NSError **)error {
    if (!data) return nil;
    const void *ptr = NULL;
    size_t len = 0;
    dispatch_data_t contig = dispatch_data_create_map(data, &ptr, &len);
    if (!contig || !ptr || !len) return nil;
    uint64_t inS[3] = {(uint64_t)(uintptr_t)ptr, len, 0};
    uint64_t handle = 0;
    uint32_t outC = 1;
    kern_return_t kr = IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_CREATE_LIBRARY, inS, 3, &handle, &outC);
    (void)contig;
    if (kr != KERN_SUCCESS || !handle) {
        if (error) *error = [NSError errorWithDomain:@"VMIAMetal" code:-1 userInfo:nil];
        return nil;
    }
    VMIAMetalLibrary *lib = [VMIAMetalLibrary new];
    lib->_device = self;
    lib->_handle = (uint32_t)handle;
    return (id<MTLLibrary>)lib;
}

- (id<MTLLibrary>)newLibraryWithURL:(NSURL *)url error:(NSError **)error {
    NSData *bytes = [NSData dataWithContentsOfURL:url options:0 error:error];
    if (!bytes) return nil;
    dispatch_data_t dd = dispatch_data_create(bytes.bytes, bytes.length, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    return [self newLibraryWithData:dd error:error];
}

- (id<MTLLibrary>)newLibraryWithFile:(NSString *)filepath error:(NSError **)error {
    return [self newLibraryWithURL:[NSURL fileURLWithPath:filepath] error:error];
}
static int32_t vmia_stitch_serialize_node(id node, NSMapTable *nodeMap, NSMutableData *nodeBuf, uint32_t *nextIndex) {
    if (!node) return -1;
    NSNumber *existing = [nodeMap objectForKey:node];
    if (existing) return existing.intValue;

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

    VmiaGpuStitchedNodeHeader nh = {0};
    NSString *name = nil;
    NSArray *args = nil;
    NSArray *ctrlDeps = nil;

    if (clsEarlyRet && [node isKindOfClass:clsEarlyRet]) {
        nh.kind = VMIA_GPU_STITCH_NODE_EARLY_RETURN;
        MTLFunctionStitchingFunctionNode *fn = (MTLFunctionStitchingFunctionNode *)node;
        args = fn.arguments;
        if ((!args || args.count == 0) && [node respondsToSelector:sel_registerName("condition")]) {
            id cond = ((id (*)(id, SEL))objc_msgSend)(node, sel_registerName("condition"));
            if (cond) args = @[cond];
        }
        ctrlDeps = fn.controlDependencies;
    } else if (clsFuncSPI && [node isKindOfClass:clsFuncSPI]) {
        nh.kind = VMIA_GPU_STITCH_NODE_FUNCTION_SPI;
        MTLFunctionStitchingFunctionNode *fn = (MTLFunctionStitchingFunctionNode *)node;
        name = fn.name;
        args = fn.arguments;
        ctrlDeps = fn.controlDependencies;
        if ([node respondsToSelector:sel_registerName("isEarlyReturn")]) {
            BOOL er = ((BOOL (*)(id, SEL))objc_msgSend)(node, sel_registerName("isEarlyReturn"));
            if (er) nh.flags |= VMIA_GPU_STITCH_NODE_IS_EARLY_RETURN;
        }
    } else if ([node isKindOfClass:[MTLFunctionStitchingFunctionNode class]]) {
        nh.kind = VMIA_GPU_STITCH_NODE_FUNCTION;
        MTLFunctionStitchingFunctionNode *fn = (MTLFunctionStitchingFunctionNode *)node;
        name = fn.name;
        args = fn.arguments;
        ctrlDeps = fn.controlDependencies;
    } else if ([node isKindOfClass:[MTLFunctionStitchingInputNode class]]) {
        nh.kind = VMIA_GPU_STITCH_NODE_INPUT;
        nh.value0 = (uint64_t)((MTLFunctionStitchingInputNode *)node).argumentIndex;
    } else if (clsTPIG && [node isKindOfClass:clsTPIG]) {
        nh.kind = VMIA_GPU_STITCH_NODE_BUILTIN_TPIG;
    } else if (clsTPITG && [node isKindOfClass:clsTPITG]) {
        nh.kind = VMIA_GPU_STITCH_NODE_BUILTIN_TPITG;
    } else if (clsInBufAddr && [node isKindOfClass:clsInBufAddr]) {
        nh.kind = VMIA_GPU_STITCH_NODE_INPUT_BUFFER_ADDR;
        nh.value0 = (uint64_t)((NSUInteger (*)(id, SEL))objc_msgSend)(node, sel_registerName("bindIndex"));
        nh.value1 = (uint64_t)((NSUInteger (*)(id, SEL))objc_msgSend)(node, sel_registerName("byteOffset"));
        if (((BOOL (*)(id, SEL))objc_msgSend)(node, sel_registerName("dereference")))
            nh.flags |= VMIA_GPU_STITCH_NODE_DEREF;
    } else if (clsInBuf && [node isKindOfClass:clsInBuf]) {
        nh.kind = VMIA_GPU_STITCH_NODE_INPUT_BUFFER;
        nh.value0 = (uint64_t)((NSUInteger (*)(id, SEL))objc_msgSend)(node, sel_registerName("bindIndex"));
    } else if (clsInTex && [node isKindOfClass:clsInTex]) {
        nh.kind = VMIA_GPU_STITCH_NODE_INPUT_TEXTURE;
        nh.value0 = (uint64_t)((NSUInteger (*)(id, SEL))objc_msgSend)(node, sel_registerName("bindIndex"));
    } else if (clsInSamp && [node isKindOfClass:clsInSamp]) {
        nh.kind = VMIA_GPU_STITCH_NODE_INPUT_SAMPLER;
        nh.value0 = (uint64_t)((NSUInteger (*)(id, SEL))objc_msgSend)(node, sel_registerName("bindIndex"));
    } else if (clsInTG && [node isKindOfClass:clsInTG]) {
        nh.kind = VMIA_GPU_STITCH_NODE_INPUT_THREADGROUP;
        nh.value0 = (uint64_t)((NSUInteger (*)(id, SEL))objc_msgSend)(node, sel_registerName("bindIndex"));
    } else if (clsInIB && [node isKindOfClass:clsInIB]) {
        nh.kind = VMIA_GPU_STITCH_NODE_INPUT_IMAGEBLOCK;
        nh.value0 = (uint64_t)((NSUInteger (*)(id, SEL))objc_msgSend)(node, sel_registerName("bindIndex"));
    } else {
        return -2;
    }

    uint32_t argCount = (uint32_t)args.count;
    uint32_t ctrlCount = (uint32_t)ctrlDeps.count;
    uint32_t *argIdx = argCount ? malloc(argCount * sizeof(uint32_t)) : NULL;
    uint32_t *ctrlIdx = ctrlCount ? malloc(ctrlCount * sizeof(uint32_t)) : NULL;
    for (uint32_t i = 0; i < argCount; ++i) {
        int32_t idx = vmia_stitch_serialize_node(args[i], nodeMap, nodeBuf, nextIndex);
        if (idx < 0) { free(argIdx); free(ctrlIdx); return -2; }
        argIdx[i] = (uint32_t)idx;
    }
    for (uint32_t i = 0; i < ctrlCount; ++i) {
        int32_t idx = vmia_stitch_serialize_node(ctrlDeps[i], nodeMap, nodeBuf, nextIndex);
        if (idx < 0) { free(argIdx); free(ctrlIdx); return -2; }
        ctrlIdx[i] = (uint32_t)idx;
    }

    const char *nameUtf8 = name ? name.UTF8String : "";
    nh.name_len = (uint32_t)strlen(nameUtf8);
    nh.arg_count = argCount;
    nh.ctrl_dep_count = ctrlCount;

    uint32_t myIndex = (*nextIndex)++;
    [nodeMap setObject:@(myIndex) forKey:node];

    [nodeBuf appendBytes:&nh length:sizeof(nh)];
    if (nh.name_len) [nodeBuf appendBytes:nameUtf8 length:nh.name_len];
    if (argCount) [nodeBuf appendBytes:argIdx length:argCount * sizeof(uint32_t)];
    if (ctrlCount) [nodeBuf appendBytes:ctrlIdx length:ctrlCount * sizeof(uint32_t)];
    free(argIdx);
    free(ctrlIdx);
    return (int32_t)myIndex;
}

- (id<MTLLibrary>)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor error:(NSError **)error {
    if (!descriptor) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:nil];
        return nil;
    }
    Class clsDescSPI = NSClassFromString(@"MTLStitchedLibraryDescriptorSPI");
    Class clsGraphSPI = NSClassFromString(@"MTLFunctionStitchingGraphSPI");
    Class clsAttrKernel = NSClassFromString(@"MTLFunctionStitchingAttributeKernel");

    NSArray<id<MTLFunction>> *funcs = descriptor.functions ?: @[];
    NSArray<MTLFunctionStitchingGraph *> *graphs = descriptor.functionGraphs ?: @[];

    VmiaGpuStitchedHeader hdr = {
        .magic = VMIA_GPU_STITCH_MAGIC,
        .flags = (clsDescSPI && [descriptor isKindOfClass:clsDescSPI]) ? VMIA_GPU_STITCH_DESC_SPI : 0u,
        .options = (uint64_t)descriptor.options,
        .function_count = (uint32_t)funcs.count,
        .graph_count = (uint32_t)graphs.count,
    };
    NSMutableData *buf = [NSMutableData dataWithCapacity:4096];
    [buf appendBytes:&hdr length:sizeof(hdr)];
    for (id<MTLFunction> f in funcs) {
        if (![f isKindOfClass:[VMIAMetalFunction class]]) {
            if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:nil];
            return nil;
        }
        uint32_t fh = ((VMIAMetalFunction *)f)->_handle;
        [buf appendBytes:&fh length:sizeof(fh)];
    }

    for (MTLFunctionStitchingGraph *g in graphs) {
        NSMapTable *nodeMap = [NSMapTable mapTableWithKeyOptions:NSMapTableObjectPointerPersonality | NSMapTableStrongMemory
                                                    valueOptions:NSMapTableStrongMemory];
        NSMutableData *nodeBuf = [NSMutableData dataWithCapacity:1024];
        uint32_t nextIndex = 0;

        NSArray *gnodes = g.nodes ?: @[];
        uint32_t gnodeCount = (uint32_t)gnodes.count;
        uint32_t *gnodeIdx = gnodeCount ? malloc(gnodeCount * sizeof(uint32_t)) : NULL;
        for (uint32_t i = 0; i < gnodeCount; ++i) {
            int32_t idx = vmia_stitch_serialize_node(gnodes[i], nodeMap, nodeBuf, &nextIndex);
            if (idx < 0) {
                free(gnodeIdx);
                if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:nil];
                return nil;
            }
            gnodeIdx[i] = (uint32_t)idx;
        }
        int32_t outIdx = -1;
        if (g.outputNode) {
            outIdx = vmia_stitch_serialize_node(g.outputNode, nodeMap, nodeBuf, &nextIndex);
            if (outIdx < 0) {
                free(gnodeIdx);
                if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorUnsupported userInfo:nil];
                return nil;
            }
        }

        uint32_t attrMask = 0;
        for (id attr in (g.attributes ?: @[])) {
            if ([attr isKindOfClass:[MTLFunctionStitchingAttributeAlwaysInline class]])
                attrMask |= VMIA_GPU_STITCH_ATTR_ALWAYS_INLINE;
            else if (clsAttrKernel && [attr isKindOfClass:clsAttrKernel])
                attrMask |= VMIA_GPU_STITCH_ATTR_KERNEL;
        }

        const char *gnameUtf8 = g.functionName ? g.functionName.UTF8String : "";
        VmiaGpuStitchedGraphHeader gh = {
            .flags = (clsGraphSPI && [g isKindOfClass:clsGraphSPI]) ? VMIA_GPU_STITCH_GRAPH_SPI : 0u,
            .attr_mask = attrMask,
            .name_len = (uint32_t)strlen(gnameUtf8),
            .total_node_count = nextIndex,
            .graph_node_count = gnodeCount,
            .output_node_index = outIdx,
        };
        [buf appendBytes:&gh length:sizeof(gh)];
        if (gh.name_len) [buf appendBytes:gnameUtf8 length:gh.name_len];
        [buf appendData:nodeBuf];
        if (gnodeCount) [buf appendBytes:gnodeIdx length:gnodeCount * sizeof(uint32_t)];
        free(gnodeIdx);
    }

    uint64_t inS[2] = {(uint64_t)(uintptr_t)buf.bytes, (uint64_t)buf.length};
    uint64_t handle = 0;
    uint32_t outC = 1;
    kern_return_t kr = IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_CREATE_STITCHED_LIBRARY, inS, 2, &handle, &outC);
    if (kr != KERN_SUCCESS || !handle) {
        if (error) *error = [NSError errorWithDomain:MTLLibraryErrorDomain code:MTLLibraryErrorCompileFailure userInfo:nil];
        return nil;
    }
    VMIAMetalLibrary *lib = [VMIAMetalLibrary new];
    lib->_device = self;
    lib->_handle = (uint32_t)handle;
    return (id<MTLLibrary>)lib;
}
- (void)newLibraryWithStitchedDescriptor:(MTLStitchedLibraryDescriptor *)descriptor
                       completionHandler:(MTLNewLibraryCompletionHandler)completionHandler {
    NSError *err = nil;
    id<MTLLibrary> lib = [self newLibraryWithStitchedDescriptor:descriptor error:&err];
    if (completionHandler) completionHandler(lib, err);
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor error:(NSError **)error {
    if (!descriptor) return nil;
    VmiaGpuRenderPipelineDesc rpd = {0};
    if ([descriptor.vertexFunction isKindOfClass:[VMIAMetalFunction class]]) {
        VMIAMetalFunction *vf = (VMIAMetalFunction *)descriptor.vertexFunction;
        rpd.vertex_library = vf->_library->_handle;
        rpd.vertex_function_handle = vf->_handle;
        strlcpy(rpd.vertex_function, vf->_fnName.UTF8String, sizeof(rpd.vertex_function));
    }
    if ([descriptor.fragmentFunction isKindOfClass:[VMIAMetalFunction class]]) {
        VMIAMetalFunction *ff = (VMIAMetalFunction *)descriptor.fragmentFunction;
        rpd.fragment_library = ff->_library->_handle;
        rpd.fragment_function_handle = ff->_handle;
        strlcpy(rpd.fragment_function, ff->_fnName.UTF8String, sizeof(rpd.fragment_function));
    }
    for (NSUInteger i = 0; i < VMIA_GPU_MAX_COLOR_ATTACHMENTS; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = descriptor.colorAttachments[i];
        if (!ca || ca.pixelFormat == MTLPixelFormatInvalid) continue;
        rpd.colors[i].pixel_format = (uint32_t)ca.pixelFormat;
        rpd.colors[i].blending_enabled = ca.blendingEnabled ? 1u : 0u;
        rpd.colors[i].rgb_blend_op = (uint32_t)ca.rgbBlendOperation;
        rpd.colors[i].alpha_blend_op = (uint32_t)ca.alphaBlendOperation;
        rpd.colors[i].src_rgb_factor = (uint32_t)ca.sourceRGBBlendFactor;
        rpd.colors[i].dst_rgb_factor = (uint32_t)ca.destinationRGBBlendFactor;
        rpd.colors[i].src_alpha_factor = (uint32_t)ca.sourceAlphaBlendFactor;
        rpd.colors[i].dst_alpha_factor = (uint32_t)ca.destinationAlphaBlendFactor;
        rpd.colors[i].write_mask = (uint32_t)ca.writeMask;
        rpd.color_count = (uint32_t)(i + 1);
    }
    rpd.depth_format = (uint32_t)descriptor.depthAttachmentPixelFormat;
    rpd.stencil_format = (uint32_t)descriptor.stencilAttachmentPixelFormat;
    rpd.sample_count = (uint32_t)descriptor.rasterSampleCount;
    rpd.input_primitive_topology = (uint32_t)descriptor.inputPrimitiveTopology;
    rpd.alpha_to_coverage = descriptor.alphaToCoverageEnabled ? 1u : 0u;
    rpd.alpha_to_one = descriptor.alphaToOneEnabled ? 1u : 0u;
    rpd.rasterization_enabled = descriptor.rasterizationEnabled ? 1u : 2u;
    rpd.max_tessellation_factor = (uint32_t)descriptor.maxTessellationFactor;
    rpd.tessellation_factor_scale_enabled = descriptor.tessellationFactorScaleEnabled ? 1u : 0u;
    rpd.tessellation_factor_format = (uint32_t)descriptor.tessellationFactorFormat;
    rpd.tessellation_control_point_index_type = (uint32_t)descriptor.tessellationControlPointIndexType;
    rpd.tessellation_factor_step_function = (uint32_t)descriptor.tessellationFactorStepFunction;
    rpd.tessellation_output_winding_order = (uint32_t)descriptor.tessellationOutputWindingOrder;
    rpd.tessellation_partition_mode = (uint32_t)descriptor.tessellationPartitionMode;
    rpd.max_vertex_amplification_count = (uint32_t)descriptor.maxVertexAmplificationCount;
    rpd.support_icb = descriptor.supportIndirectCommandBuffers ? 1u : 0u;
    if (descriptor.vertexDescriptor) {
        MTLVertexDescriptor *vd = descriptor.vertexDescriptor;
        for (NSUInteger i = 0; i < 31 && rpd.vertex_attr_count < 16; ++i) {
            MTLVertexAttributeDescriptor *a = vd.attributes[i];
            if (!a || a.format == MTLVertexFormatInvalid) continue;
            rpd.vertex_attrs[rpd.vertex_attr_count++] = (VmiaGpuVertexAttrDesc){
                .index = (uint32_t)i,
                .format = (uint32_t)a.format,
                .offset = (uint32_t)a.offset,
                .buffer_index = (uint32_t)a.bufferIndex,
            };
        }
        for (NSUInteger i = 0; i < 31 && rpd.vertex_layout_count < 16; ++i) {
            MTLVertexBufferLayoutDescriptor *l = vd.layouts[i];
            if (!l || l.stride == 0) continue;
            rpd.vertex_layouts[rpd.vertex_layout_count++] = (VmiaGpuVertexLayoutDesc){
                .index = (uint32_t)i,
                .stride = (uint32_t)l.stride,
                .step_function = (uint32_t)l.stepFunction,
                .step_rate = (uint32_t)l.stepRate,
            };
        }
    }
    NSMutableArray *matKeep = [NSMutableArray array];
    NSArray<MTLLinkedFunctions *> *lfList = @[
        descriptor.fragmentLinkedFunctions ?: [MTLLinkedFunctions linkedFunctions],
        descriptor.vertexLinkedFunctions ?: [MTLLinkedFunctions linkedFunctions],
    ];
    for (MTLLinkedFunctions *lf in lfList) {
        NSArray *pairs = @[lf.functions ?: @[], lf.privateFunctions ?: @[]];
        for (NSUInteger pi = 0; pi < 2; ++pi) {
            int isPriv = (pi == 1);
            for (id<MTLFunction> fn in pairs[pi]) {
                if (![fn isKindOfClass:[VMIAMetalFunction class]] || rpd.linked_function_count >= 16) continue;
                VMIAMetalFunction *vf = (VMIAMetalFunction *)fn;
                if (!vf->_handle) {
                    id<MTLFunction> mat = [vf->_library newFunctionWithName:vf->_fnName constantValues:[MTLFunctionConstantValues new] error:nil];
                    if ([mat isKindOfClass:[VMIAMetalFunction class]]) {
                        [matKeep addObject:mat];
                        vf = (VMIAMetalFunction *)mat;
                    }
                }
                if (vf->_handle) {
                    int dup = 0;
                    for (uint32_t k = 0; k < rpd.linked_function_count; ++k)
                        if (rpd.linked_functions[k] == vf->_handle) { dup = 1; break; }
                    if (!dup) {
                        uint32_t idx = rpd.linked_function_count++;
                        rpd.linked_functions[idx] = vf->_handle;
                        if (isPriv) rpd.linked_is_private_mask |= (1u << idx);
                    }
                }
            }
        }
    }
    uint64_t outS[4] = {0};
    uint32_t outC = 4;
    if (IOConnectCallMethod(_connect, VMIA_GPU_OP_CREATE_RENDER_PIPELINE, NULL, 0, &rpd, sizeof(rpd), outS, &outC, NULL, NULL) != KERN_SUCCESS || !outS[0]) {
        if (error) *error = [NSError errorWithDomain:@"VMIAMetal" code:-1 userInfo:nil];
        return nil;
    }
    VMIAMetalRenderPipelineState *pso = [VMIAMetalRenderPipelineState new];
    pso->_device = self;
    pso->_handle = (uint32_t)outS[0];
    if (outC >= 4) {
        pso->_maxTotalThreadsPerThreadgroup = (NSUInteger)outS[1];
        pso->_imageblockSampleLength = (NSUInteger)outS[3];
    }
    return (id<MTLRenderPipelineState>)pso;
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    if (!descriptor || ![descriptor.tileFunction isKindOfClass:[VMIAMetalFunction class]]) return nil;
    VMIAMetalFunction *fn = (VMIAMetalFunction *)descriptor.tileFunction;
    VmiaGpuTilePipelineDesc tpd = {0};
    tpd.tile_library = fn->_library->_handle;
    tpd.tile_function_handle = fn->_handle;
    strlcpy(tpd.tile_function, fn->_fnName.UTF8String, sizeof(tpd.tile_function));
    for (NSUInteger i = 0; i < VMIA_GPU_MAX_COLOR_ATTACHMENTS; ++i) {
        MTLTileRenderPipelineColorAttachmentDescriptor *ca = descriptor.colorAttachments[i];
        if (!ca || ca.pixelFormat == MTLPixelFormatInvalid) continue;
        tpd.color_formats[i] = (uint32_t)ca.pixelFormat;
        tpd.color_count = (uint32_t)(i + 1);
    }
    tpd.sample_count = (uint32_t)descriptor.rasterSampleCount;
    tpd.threadgroup_size_matches_tile_size = descriptor.threadgroupSizeMatchesTileSize ? 1u : 0u;
    tpd.max_total_threads = (uint32_t)descriptor.maxTotalThreadsPerThreadgroup;
    NSMutableArray *matKeep = [NSMutableArray array];
    MTLLinkedFunctions *lf = descriptor.linkedFunctions;
    if (lf) {
        NSArray *pairs = @[lf.functions ?: @[], lf.privateFunctions ?: @[]];
        for (NSUInteger pi = 0; pi < 2; ++pi) {
            int isPriv = (pi == 1);
            for (id<MTLFunction> lfn in pairs[pi]) {
                if (![lfn isKindOfClass:[VMIAMetalFunction class]] || tpd.linked_function_count >= 16) continue;
                VMIAMetalFunction *vf = (VMIAMetalFunction *)lfn;
                if (!vf->_handle) {
                    id<MTLFunction> mat = [vf->_library newFunctionWithName:vf->_fnName constantValues:[MTLFunctionConstantValues new] error:nil];
                    if ([mat isKindOfClass:[VMIAMetalFunction class]]) {
                        [matKeep addObject:mat];
                        vf = (VMIAMetalFunction *)mat;
                    }
                }
                if (vf->_handle) {
                    uint32_t idx = tpd.linked_function_count++;
                    tpd.linked_functions[idx] = vf->_handle;
                    if (isPriv) tpd.linked_is_private_mask |= (1u << idx);
                }
            }
        }
    }
    uint64_t outS[4] = {0};
    uint32_t outC = 4;
    if (IOConnectCallMethod(_connect, VMIA_GPU_OP_CREATE_TILE_PIPELINE, NULL, 0, &tpd, sizeof(tpd), outS, &outC, NULL, NULL) != KERN_SUCCESS || !outS[0]) {
        if (error) *error = [NSError errorWithDomain:@"VMIAMetal" code:-1 userInfo:nil];
        return nil;
    }
    VMIAMetalRenderPipelineState *pso = [VMIAMetalRenderPipelineState new];
    pso->_device = self;
    pso->_handle = (uint32_t)outS[0];
    if (outC >= 4) {
        pso->_maxTotalThreadsPerThreadgroup = (NSUInteger)outS[1];
        pso->_imageblockSampleLength = (NSUInteger)outS[3];
    }
    return (id<MTLRenderPipelineState>)pso;
}

- (void)newRenderPipelineStateWithTileDescriptor:(MTLTileRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)completionHandler {
    NSError *err = nil;
    MTLRenderPipelineReflection *refl = nil;
    id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithTileDescriptor:descriptor options:options reflection:&refl error:&err];
    if (completionHandler) completionHandler(pso, refl, err);
}

- (id<MTLRenderPipelineState>)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options reflection:(MTLAutoreleasedRenderPipelineReflection *)reflection error:(NSError **)error {
    (void)options;
    id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:descriptor error:error];
    if (reflection) {
        if (pso && descriptor) {
            VMIAMetalRenderPipelineReflection *refl = [VMIAMetalRenderPipelineReflection new];
            refl->_vertexArguments = vmia_query_func_reflection(_connect, descriptor.vertexFunction);
            refl->_fragmentArguments = vmia_query_func_reflection(_connect, descriptor.fragmentFunction);
            *reflection = refl;
        } else {
            *reflection = nil;
        }
    }
    return pso;
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor completionHandler:(MTLNewRenderPipelineStateCompletionHandler)completionHandler {
    NSError *err = nil;
    id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:descriptor error:&err];
    if (completionHandler) completionHandler(pso, err);
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)descriptor options:(MTLPipelineOption)options completionHandler:(MTLNewRenderPipelineStateWithReflectionCompletionHandler)completionHandler {
    NSError *err = nil;
    MTLRenderPipelineReflection *refl = nil;
    id<MTLRenderPipelineState> pso = [self newRenderPipelineStateWithDescriptor:descriptor options:options reflection:&refl error:&err];
    if (completionHandler) completionHandler(pso, refl, err);
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction error:(NSError **)error {
    if (![computeFunction isKindOfClass:[VMIAMetalFunction class]]) return nil;
    VMIAMetalFunction *fn = (VMIAMetalFunction *)computeFunction;
    VmiaGpuComputePipelineDesc cpd = {0};
    cpd.library = fn->_library->_handle;
    cpd.function_handle = fn->_handle;
    strlcpy(cpd.function_name, fn->_fnName.UTF8String, sizeof(cpd.function_name));
    uint64_t outS[4] = {0};
    uint32_t outC = 4;
    if (IOConnectCallMethod(_connect, VMIA_GPU_OP_CREATE_COMPUTE_PIPELINE, NULL, 0, &cpd, sizeof(cpd), outS, &outC, NULL, NULL) != KERN_SUCCESS || !outS[0]) {
        if (error) *error = [NSError errorWithDomain:@"VMIAMetal" code:-1 userInfo:nil];
        return nil;
    }
    VMIAMetalComputePipelineState *pso = [VMIAMetalComputePipelineState new];
    pso->_device = self;
    pso->_handle = (uint32_t)outS[0];
    if (outC >= 4) {
        pso->_maxTotalThreadsPerThreadgroup = (NSUInteger)outS[1];
        pso->_threadExecutionWidth = (NSUInteger)outS[2];
        pso->_staticThreadgroupMemoryLength = (NSUInteger)outS[3];
    }
    return (id<MTLComputePipelineState>)pso;
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction options:(MTLPipelineOption)options reflection:(MTLAutoreleasedComputePipelineReflection *)reflection error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    return [self newComputePipelineStateWithFunction:computeFunction error:error];
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction completionHandler:(MTLNewComputePipelineStateCompletionHandler)completionHandler {
    NSError *err = nil;
    id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:computeFunction error:&err];
    if (completionHandler) completionHandler(pso, err);
}

- (void)newComputePipelineStateWithFunction:(id<MTLFunction>)computeFunction options:(MTLPipelineOption)options completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)completionHandler {
    NSError *err = nil;
    MTLComputePipelineReflection *refl = nil;
    id<MTLComputePipelineState> pso = [self newComputePipelineStateWithFunction:computeFunction options:options reflection:&refl error:&err];
    if (completionHandler) completionHandler(pso, refl, err);
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor options:(MTLPipelineOption)options reflection:(MTLAutoreleasedComputePipelineReflection *)reflection error:(NSError **)error {
    (void)options;
    if (reflection) *reflection = nil;
    if (!descriptor || ![descriptor.computeFunction isKindOfClass:[VMIAMetalFunction class]]) return nil;
    VMIAMetalFunction *fn = (VMIAMetalFunction *)descriptor.computeFunction;
    VmiaGpuComputePipelineDesc cpd = {0};
    cpd.library = fn->_library->_handle;
    cpd.function_handle = fn->_handle;
    strlcpy(cpd.function_name, fn->_fnName.UTF8String, sizeof(cpd.function_name));
    cpd.threadgroup_size_is_multiple = descriptor.threadGroupSizeIsMultipleOfThreadExecutionWidth ? 1u : 0u;
    cpd.max_total_threads = (uint32_t)descriptor.maxTotalThreadsPerThreadgroup;
    if (descriptor.stageInputDescriptor) {
        MTLStageInputOutputDescriptor *sid = descriptor.stageInputDescriptor;
        for (NSUInteger i = 0; i < 31 && cpd.stage_attr_count < 16; ++i) {
            MTLAttributeDescriptor *a = sid.attributes[i];
            if (!a || a.format == MTLAttributeFormatInvalid) continue;
            cpd.stage_attrs[cpd.stage_attr_count++] = (VmiaGpuVertexAttrDesc){
                .index = (uint32_t)i,
                .format = (uint32_t)a.format,
                .offset = (uint32_t)a.offset,
                .buffer_index = (uint32_t)a.bufferIndex,
            };
        }
        for (NSUInteger i = 0; i < 31 && cpd.stage_layout_count < 16; ++i) {
            MTLBufferLayoutDescriptor *l = sid.layouts[i];
            if (!l || l.stride == 0) continue;
            cpd.stage_layouts[cpd.stage_layout_count++] = (VmiaGpuVertexLayoutDesc){
                .index = (uint32_t)i,
                .stride = (uint32_t)l.stride,
                .step_function = (uint32_t)l.stepFunction,
                .step_rate = (uint32_t)l.stepRate,
            };
        }
        cpd.stage_index_type = (uint32_t)sid.indexType;
        cpd.stage_index_buffer_index = (uint32_t)sid.indexBufferIndex;
    }
    NSMutableArray *matKeep = [NSMutableArray array];
    MTLLinkedFunctions *lf = descriptor.linkedFunctions;
    if (lf) {
        NSArray *pairs = @[lf.functions ?: @[], lf.privateFunctions ?: @[]];
        for (NSUInteger pi = 0; pi < 2; ++pi) {
            int isPriv = (pi == 1);
            for (id<MTLFunction> lfn in pairs[pi]) {
                if (![lfn isKindOfClass:[VMIAMetalFunction class]] || cpd.linked_function_count >= 16) continue;
                VMIAMetalFunction *vf = (VMIAMetalFunction *)lfn;
                if (!vf->_handle) {
                    id<MTLFunction> mat = [vf->_library newFunctionWithName:vf->_fnName constantValues:[MTLFunctionConstantValues new] error:nil];
                    if ([mat isKindOfClass:[VMIAMetalFunction class]]) {
                        [matKeep addObject:mat];
                        vf = (VMIAMetalFunction *)mat;
                    }
                }
                if (vf->_handle) {
                    uint32_t idx = cpd.linked_function_count++;
                    cpd.linked_functions[idx] = vf->_handle;
                    if (isPriv) cpd.linked_is_private_mask |= (1u << idx);
                }
            }
        }
    }
    uint64_t outS[4] = {0};
    uint32_t outC = 4;
    if (IOConnectCallMethod(_connect, VMIA_GPU_OP_CREATE_COMPUTE_PIPELINE, NULL, 0, &cpd, sizeof(cpd), outS, &outC, NULL, NULL) != KERN_SUCCESS || !outS[0]) {
        if (error) *error = [NSError errorWithDomain:@"VMIAMetal" code:-1 userInfo:nil];
        return nil;
    }
    VMIAMetalComputePipelineState *pso = [VMIAMetalComputePipelineState new];
    pso->_device = self;
    pso->_handle = (uint32_t)outS[0];
    if (outC >= 4) {
        pso->_maxTotalThreadsPerThreadgroup = (NSUInteger)outS[1];
        pso->_threadExecutionWidth = (NSUInteger)outS[2];
        pso->_staticThreadgroupMemoryLength = (NSUInteger)outS[3];
    }
    return (id<MTLComputePipelineState>)pso;
}

- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor options:(MTLPipelineOption)options completionHandler:(MTLNewComputePipelineStateWithReflectionCompletionHandler)completionHandler {
    NSError *err = nil;
    MTLComputePipelineReflection *refl = nil;
    id<MTLComputePipelineState> pso = [self newComputePipelineStateWithDescriptor:descriptor options:options reflection:&refl error:&err];
    if (completionHandler) completionHandler(pso, refl, err);
}

- (id<MTLComputePipelineState>)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor *)descriptor error:(NSError **)error {
    return [self newComputePipelineStateWithDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil error:error];
}

- (id<MTLSamplerState>)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)descriptor {
    VmiaGpuSamplerDesc sd = {
        .min_filter = (uint32_t)descriptor.minFilter,
        .mag_filter = (uint32_t)descriptor.magFilter,
        .mip_filter = (uint32_t)descriptor.mipFilter,
        .s_address = (uint32_t)descriptor.sAddressMode,
        .t_address = (uint32_t)descriptor.tAddressMode,
        .r_address = (uint32_t)descriptor.rAddressMode,
        .max_anisotropy = (uint32_t)descriptor.maxAnisotropy,
        .normalized_coords = descriptor.normalizedCoordinates ? 1u : 0u,
        .lod_min_clamp = descriptor.lodMinClamp,
        .lod_max_clamp = descriptor.lodMaxClamp,
        .lod_average = descriptor.lodAverage ? 1u : 0u,
        .compare_function = (uint32_t)descriptor.compareFunction,
        .border_color = (uint32_t)descriptor.borderColor,
        .has_lod_clamp = 1u,
    };
    uint64_t handle = 0;
    uint32_t outC = 1;
    IOConnectCallMethod(_connect, VMIA_GPU_OP_CREATE_SAMPLER, NULL, 0, &sd, sizeof(sd), &handle, &outC, NULL, NULL);
    VMIAMetalSamplerState *ss = [[VMIAMetalSamplerState alloc] initWithDevice:(id<MTLDevice>)self samplerDescriptor:descriptor];
    ss->_device = self;
    ss->_handle = (uint32_t)handle;
    return (id<MTLSamplerState>)ss;
}

- (id<MTLDepthStencilState>)newDepthStencilStateWithDescriptor:(MTLDepthStencilDescriptor *)descriptor {
    VmiaGpuDepthStencilDesc dsd = {0};
    dsd.depth_compare = (uint32_t)descriptor.depthCompareFunction;
    dsd.depth_write_enabled = descriptor.depthWriteEnabled ? 1u : 0u;
    if (descriptor.frontFaceStencil) {
        MTLStencilDescriptor *s = descriptor.frontFaceStencil;
        dsd.front_stencil = (VmiaGpuStencilDesc){
            .enabled = 1u,
            .stencil_compare = (uint32_t)s.stencilCompareFunction,
            .stencil_failure_op = (uint32_t)s.stencilFailureOperation,
            .depth_failure_op = (uint32_t)s.depthFailureOperation,
            .depth_stencil_pass_op = (uint32_t)s.depthStencilPassOperation,
            .read_mask = s.readMask,
            .write_mask = s.writeMask,
        };
    }
    if (descriptor.backFaceStencil) {
        MTLStencilDescriptor *s = descriptor.backFaceStencil;
        dsd.back_stencil = (VmiaGpuStencilDesc){
            .enabled = 1u,
            .stencil_compare = (uint32_t)s.stencilCompareFunction,
            .stencil_failure_op = (uint32_t)s.stencilFailureOperation,
            .depth_failure_op = (uint32_t)s.depthFailureOperation,
            .depth_stencil_pass_op = (uint32_t)s.depthStencilPassOperation,
            .read_mask = s.readMask,
            .write_mask = s.writeMask,
        };
    }
    uint64_t handle = 0;
    uint32_t outC = 1;
    IOConnectCallMethod(_connect, VMIA_GPU_OP_CREATE_DEPTH_STENCIL, NULL, 0, &dsd, sizeof(dsd), &handle, &outC, NULL, NULL);
    VMIAMetalDepthStencilState *ds = [[VMIAMetalDepthStencilState alloc] initWithDevice:(id<MTLDevice>)self depthStencilDescriptor:descriptor];
    ds->_device = self;
    ds->_handle = (uint32_t)handle;
    return (id<MTLDepthStencilState>)ds;
}

// Common MTLDevice / MTLDeviceSPI properties & factories queried by SkyLight / QuartzCore.
- (BOOL)supportsTextureSampleCount:(NSUInteger)sampleCount {
    return sampleCount == 1 || sampleCount == 2 || sampleCount == 4;
}
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)format { (void)format; return 64; }
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)format { (void)format; return 64; }
- (NSUInteger)linearTextureAlignmentBytes { return 64; }
- (NSUInteger)maxThreadgroupMemoryLength { return 32768; }
- (NSUInteger)maxArgumentBufferSamplerCount { return 16; }
- (id<MTLArgumentEncoder>)newArgumentEncoderWithArguments:(NSArray<MTLArgumentDescriptor *> *)arguments {
    if (!arguments || arguments.count == 0) return nil;
    NSArray<MTLArgumentDescriptor *> *sorted = [arguments sortedArrayUsingComparator:^NSComparisonResult(MTLArgumentDescriptor *a, MTLArgumentDescriptor *b) {
        if (a.index < b.index) return NSOrderedAscending;
        if (a.index > b.index) return NSOrderedDescending;
        return NSOrderedSame;
    }];
    VmiaGpuArgBufLayout lay;
    memset(&lay, 0, sizeof(lay));
    uint32_t off = 0u, maxAl = 16u;
    for (MTLArgumentDescriptor *d in sorted) {
        uint32_t sz = 4u, al = 4u, kind = 0u;
        switch (d.dataType) {
        case MTLDataTypeTexture: sz = 8u; al = 8u; kind = 2u; break;
        case MTLDataTypeSampler: sz = 8u; al = 8u; kind = 3u; break;
        case MTLDataTypePointer:
        case MTLDataTypeRenderPipeline:
        case MTLDataTypeComputePipeline:
        case MTLDataTypeIndirectCommandBuffer:
            sz = 8u; al = 8u; kind = 1u; break;
        case MTLDataTypeFloat4: case MTLDataTypeInt4: case MTLDataTypeUInt4:
        case MTLDataTypeFloat3: case MTLDataTypeInt3: case MTLDataTypeUInt3:
            sz = 16u; al = 16u; break;
        case MTLDataTypeFloat2: case MTLDataTypeInt2: case MTLDataTypeUInt2:
        case MTLDataTypeHalf4: case MTLDataTypeShort4: case MTLDataTypeUShort4:
        case MTLDataTypeHalf3: case MTLDataTypeShort3: case MTLDataTypeUShort3:
            sz = 8u; al = 8u; break;
        case MTLDataTypeFloat: case MTLDataTypeInt: case MTLDataTypeUInt:
        case MTLDataTypeHalf2: case MTLDataTypeShort2: case MTLDataTypeUShort2:
        case MTLDataTypeChar4: case MTLDataTypeUChar4: case MTLDataTypeChar3: case MTLDataTypeUChar3:
            sz = 4u; al = 4u; break;
        case MTLDataTypeHalf: case MTLDataTypeShort: case MTLDataTypeUShort:
        case MTLDataTypeChar2: case MTLDataTypeUChar2:
            sz = 2u; al = 2u; break;
        case MTLDataTypeBool: case MTLDataTypeChar: case MTLDataTypeUChar:
            sz = 1u; al = 1u; break;
        case MTLDataTypeFloat4x4: sz = 64u; al = 16u; break;
        case MTLDataTypeFloat3x3: sz = 48u; al = 16u; break;
        case MTLDataTypeFloat2x2: sz = 16u; al = 8u; break;
        default: sz = 16u; al = 16u; break;
        }
        if (al > maxAl) maxAl = al;
        NSUInteger cnt = d.arrayLength ? d.arrayLength : 1;
        for (NSUInteger ai = 0; ai < cnt && lay.field_count < 32u; ++ai) {
            off = (off + al - 1u) & ~(al - 1u);
            VmiaGpuArgBufField *f = &lay.fields[lay.field_count++];
            f->field_id = (uint32_t)(d.index + ai);
            f->byte_offset = off;
            f->byte_size = sz;
            f->kind = kind;
            off += sz;
        }
    }
    lay.encoded_length = (off + maxAl - 1u) & ~(maxAl - 1u);
    if (lay.encoded_length == 0u) lay.encoded_length = 16u;
    lay.alignment = maxAl;
    VMIAMetalArgumentEncoder *enc = [VMIAMetalArgumentEncoder new];
    enc->_device = self;
    enc->_layout = lay;
    return enc;
}
- (NSUInteger)currentAllocatedSize { return 0; }
- (uint64_t)sharedMemorySize { return [self recommendedMaxWorkingSetSize]; }
- (uint64_t)dedicatedMemorySize { return 0; }
- (uint64_t)maxTransferRate { return 0; }
#if !TARGET_OS_SIMULATOR
- (MTLDeviceLocation)location { return MTLDeviceLocationBuiltIn; }
#endif
- (NSUInteger)locationNumber { return 0; }
- (uint64_t)peerGroupID { return 0; }
- (uint32_t)peerIndex { return 0; }
- (uint32_t)peerCount { return 0; }
- (MTLArgumentBuffersTier)argumentBuffersSupport { return MTLArgumentBuffersTier2; }
- (MTLReadWriteTextureTier)readWriteTextureSupport { return MTLReadWriteTextureTier2; }
- (BOOL)areRasterOrderGroupsSupported { return YES; }
- (BOOL)areProgrammableSamplePositionsSupported { return YES; }
- (BOOL)areBarycentricCoordsSupported { return NO; }
- (BOOL)isDepth24Stencil8PixelFormatSupported { return NO; }
- (BOOL)supports32BitFloatFiltering { return YES; }
- (BOOL)supports32BitMSAA { return YES; }
- (BOOL)supportsBCTextureCompression { return YES; }
- (BOOL)supportsPullModelInterpolation { return YES; }
- (BOOL)supportsQueryTextureLOD { return YES; }
- (BOOL)supportsDynamicLibraries { return NO; }
- (BOOL)supportsRenderDynamicLibraries { return NO; }
- (BOOL)supportsFunctionPointers { return YES; }
- (BOOL)supportsFunctionPointersFromRender { return YES; }
- (BOOL)supportsRaytracing { return NO; }
- (BOOL)supportsRaytracingFromRender { return NO; }
- (BOOL)supportsPrimitiveMotionBlur { return NO; }
- (BOOL)supportsShaderBarycentricCoordinates { return NO; }
- (BOOL)supportsRasterizationRateMapWithLayerCount:(NSUInteger)layerCount { (void)layerCount; return NO; }
- (BOOL)supportsCounterSampling:(MTLCounterSamplingPoint)samplingPoint { (void)samplingPoint; return NO; }
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count { return count >= 1 && count <= 4; }
- (BOOL)supportsTextureWriteRoundingMode:(MTLTextureSwizzle)mode { (void)mode; return YES; }
- (NSString *)vendorName { return @"VMIA"; }
- (NSString *)familyName { return @"Apple9"; }
- (NSString *)productName { return @"Apple VMIA Virtual GPU"; }
- (id<MTLLibrary>)newDefaultLibrary {
    return [self newDefaultLibraryWithBundle:[NSBundle mainBundle] error:nil];
}
- (id<MTLLibrary>)newDefaultLibraryWithBundle:(NSBundle *)bundle error:(NSError **)error {
    NSURL *url = [bundle URLForResource:@"default" withExtension:@"metallib"];
    if (!url) {
        if (error) *error = [NSError errorWithDomain:@"VMIAMetal" code:-2 userInfo:nil];
        return nil;
    }
    return [self newLibraryWithURL:url error:error];
}
- (id<MTLFence>)newFence {
    uint64_t handle = 0;
    uint32_t outC = 1;
    IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_CREATE_FENCE, NULL, 0, &handle, &outC);
    VMIAMetalFence *f = [VMIAMetalFence new];
    f->_device = self;
    f->_handle = (uint32_t)handle;
    return (id<MTLFence>)f;
}
- (id<MTLEvent>)newEvent {
    uint64_t inS[1] = {0};
    uint64_t handle = 0;
    uint32_t outC = 1;
    IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_CREATE_EVENT, inS, 1, &handle, &outC);
    VMIAMetalEvent *e = [VMIAMetalEvent new];
    e->_device = self;
    e->_handle = (uint32_t)handle;
    return (id<MTLEvent>)e;
}
- (id<MTLSharedEvent>)newSharedEvent {
    uint64_t inS[1] = {1};
    uint64_t handle = 0;
    uint32_t outC = 1;
    IOConnectCallScalarMethod(_connect, VMIA_GPU_OP_CREATE_EVENT, inS, 1, &handle, &outC);
    VMIAMetalSharedEvent *e = [VMIAMetalSharedEvent new];
    e->_device = self;
    e->_handle = (uint32_t)handle;
    return (id<MTLSharedEvent>)e;
}
- (id<MTLSharedEvent>)newSharedEventWithHandle:(MTLSharedEventHandle *)handle {
    (void)handle;
    return [self newSharedEvent];
}
- (id<MTLSharedEvent>)newSharedEventWithMachPort:(uint32_t)port {
    (void)port;
    return [self newSharedEvent];
}
- (id<MTLHeap>)newHeapWithDescriptor:(MTLHeapDescriptor *)descriptor {
    VMIAMetalHeap *heap = [VMIAMetalHeap new];
    heap->_device = self;
    heap->_size = descriptor.size;
    heap->_storageMode = descriptor.storageMode;
    heap->_cpuCacheMode = descriptor.cpuCacheMode;
    heap->_hazardTrackingMode = descriptor.hazardTrackingMode;
    heap->_resourceOptions = descriptor.resourceOptions;
    heap->_type = descriptor.type;
    return (id<MTLHeap>)heap;
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(MTLResourceOptions)options {
    (void)options;
    return (MTLSizeAndAlign){align_page(length), 4096};
}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(MTLTextureDescriptor *)desc {
    NSUInteger w = desc.width ? desc.width : 1;
    NSUInteger h = desc.height ? desc.height : 1;
    return (MTLSizeAndAlign){align_page(w * h * 4), 4096};
}

// Additional MTLDeviceSPI selectors queried by SkyLight / QuartzCore on macOS 26.
- (BOOL)supportPriorityBand { return NO; }
- (BOOL)supportsPriorityBand { return NO; }
- (BOOL)supportsTexture2DMultisampleArray { return YES; }
- (BOOL)supportsSharedStorageHeapResources { return YES; }
- (BOOL)supportsSharedStorageTextures { return YES; }
- (BOOL)supportsNonPrivateDepthStencilTextures { return YES; }
- (BOOL)supportsNonPrivateMSAATextures { return YES; }
- (BOOL)supportsLinearTextureFromSharedBuffer { return YES; }
- (BOOL)supportsRenderToLinearTextures { return YES; }
- (BOOL)supportsTextureSwizzle { return YES; }
- (BOOL)supportsSharedTextureHandles { return NO; }
- (BOOL)supportsPipelineLibraries { return NO; }
- (BOOL)supportsBinaryArchives { return NO; }
- (BOOL)supportsBinaryLibraries { return NO; }
- (id<MTLBinaryArchive>)newBinaryArchiveWithDescriptor:(MTLBinaryArchiveDescriptor *)descriptor error:(NSError **)error {
    (void)descriptor;
    if (error) *error = [NSError errorWithDomain:MTLBinaryArchiveDomain code:MTLBinaryArchiveErrorCompilationFailure userInfo:nil];
    return nil;
}
- (id)newPipelineLibraryWithFilePath:(NSString *)filepath error:(NSError **)error {
    (void)filepath;
    if (error) *error = [NSError errorWithDomain:@"VMIAMetal" code:-1 userInfo:nil];
    return nil;
}
- (BOOL)supportsDeadlineProfile { return NO; }
- (BOOL)supportsMemorylessRenderTargets { return YES; }
- (BOOL)supportsTileShaders { return YES; }
- (BOOL)supportsImageBlocks { return YES; }
- (BOOL)supportsRenderPassWithoutRenderTarget { return YES; }
- (BOOL)supportsProgrammableBlending { return YES; }
- (BOOL)isFramebufferReadSupported { return YES; }
- (BOOL)supportsRenderMemoryBarrier { return NO; }
- (BOOL)supportsPartialRenderMemoryBarrier { return YES; }
- (BOOL)supportsComputeMemoryBarrier { return YES; }
- (BOOL)supportsRasterOrderGroups { return YES; }
- (BOOL)supportsRasterOrderGroupsColorAttachment { return YES; }
- (BOOL)supportsCombinedMSAAStoreAndResolveAction { return YES; }
- (BOOL)supportsLayeredRendering { return YES; }
- (BOOL)supportsViewportAndScissorArray { return YES; }
- (BOOL)supportsBaseVertexInstanceDrawing { return YES; }
- (BOOL)supportsIndirectDrawAndDispatch { return YES; }
- (BOOL)supportsCountingOcclusionQuery { return YES; }
- (BOOL)supportsTextureCubeMapArray { return YES; }
- (BOOL)supportsTextureOutOfBoundsReads { return YES; }
- (BOOL)supportsSRGBwrites { return YES; }
- (BOOL)supportsBGR10A2 { return YES; }
- (BOOL)supportsRGBA10A2Gamma { return YES; }
- (BOOL)supportsColorSpaceConversions { return YES; }
- (BOOL)supportsYCBCRFormats { return YES; }
- (BOOL)supportsYCBCRFormats12 { return YES; }
- (BOOL)supportsYCBCRFormatsPQ { return YES; }
- (BOOL)supportsYCBCRFormatsXR { return YES; }
- (BOOL)supportsExtendedYUVFormats { return YES; }
- (BOOL)supportsExtendedXR10Formats { return YES; }
- (BOOL)supportsExtendedARGBFormats { return YES; }
- (BOOL)supportsASTCTextureCompression { return YES; }
- (BOOL)supportsASTCHDRTextureCompression { return YES; }
- (BOOL)supports3DASTCTextures { return YES; }
- (BOOL)supportsBlackOrWhiteSamplerBorderColors { return YES; }
- (BOOL)supportsMirrorClampToEdgeSamplerMode { return YES; }
- (BOOL)supportsCustomBorderColor { return YES; }
- (BOOL)supportsBufferlessClientStorageTexture { return NO; }
- (BOOL)supportsFloat16BCubicFiltering { return YES; }
- (BOOL)supportsFloat16BicubicFiltering { return YES; }
- (BOOL)supportsNorm16BCubicFiltering { return YES; }
- (BOOL)supportsSIMDGroup { return YES; }
- (BOOL)supportsQuadGroup { return YES; }
- (BOOL)supportsNonUniformThreadgroupSize { return YES; }
- (BOOL)supportsArrayOfTextures { return YES; }
- (BOOL)supportsArrayOfSamplers { return YES; }
- (BOOL)supportsReadWriteTextureArguments { return YES; }
- (BOOL)supportsReadWriteTextureCubeArguments { return YES; }
- (BOOL)supportsReadWriteBufferArguments { return YES; }
- (BOOL)supportsReadWriteTextureArgumentsTier2 { return YES; }
- (BOOL)supportsFragmentBufferWrites { return YES; }
- (BOOL)supportsInt64 { return YES; }
- (BOOL)supportsBFloat16Format { return YES; }
- (BOOL)supportsBFloat16Buffers { return YES; }
- (BOOL)supportsBFloat16Textures { return YES; }
- (BOOL)supportsUnalignedVertexFetch { return YES; }
- (BOOL)supportsLateEvalEvent { return YES; }
- (BOOL)supportsGFXIndirectCommandBuffers { return YES; }
- (BOOL)supportsCMPIndirectCommandBuffers { return YES; }
- (BOOL)supportsTessellation { return YES; }
- (BOOL)supportsPlacementHeap { return NO; }
- (BOOL)supportsFragmentOnlyEncoders { return YES; }
- (BOOL)supportsSeparateDepthStencil { return YES; }
- (BOOL)supportsPostDepthCoverage { return YES; }
- (BOOL)supportsStreamingCodecSignaling { return NO; }
- (NSUInteger)maxTextureWidth2D { return 16384; }
- (NSUInteger)maxTextureHeight2D { return 16384; }
- (NSUInteger)maxTextureWidth3D { return 2048; }
- (NSUInteger)maxTextureHeight3D { return 2048; }
- (NSUInteger)maxTextureDepth3D { return 2048; }
- (NSUInteger)maxTextureWidth1D { return 16384; }
- (NSUInteger)maxTextureLayers { return 2048; }
- (NSUInteger)maxColorAttachments { return 8; }
- (NSUInteger)maxVertexAttributes { return 31; }
- (NSUInteger)maxVertexBuffers { return 31; }
- (NSUInteger)maxFragmentBuffers { return 31; }
- (NSUInteger)maxComputeBuffers { return 31; }
- (NSUInteger)maxVertexTextures { return 128; }
- (NSUInteger)maxFragmentTextures { return 128; }
- (NSUInteger)maxComputeTextures { return 128; }
- (NSUInteger)maxVertexSamplers { return 16; }
- (NSUInteger)maxFragmentSamplers { return 16; }
- (NSUInteger)maxComputeSamplers { return 16; }
- (NSUInteger)maxFramebufferStorageBits { return 512; }
- (NSUInteger)maxTotalComputeThreadsPerThreadgroup { return 1024; }
- (BOOL)isMagicMIPC { return NO; }
- (BOOL)areGPUAssertionsEnabled { return NO; }
- (void)setGPUAssertionsEnabled:(BOOL)enabled { (void)enabled; }
- (BOOL)shaderDebugInfoCaching { return NO; }
- (void)setShaderDebugInfoCaching:(BOOL)enabled { (void)enabled; }
- (id)newCommandQueueWithDescriptor:(MTLCommandQueueDescriptor *)descriptor maxCommandBufferCount:(NSUInteger)count {
    (void)count;
    return [self newCommandQueueWithDescriptor:descriptor];
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)descriptor iosurface:(IOSurfaceRef)iosurface plane:(NSUInteger)plane slice:(NSUInteger)slice {
    (void)slice;
    return [self newTextureWithDescriptor:descriptor iosurface:iosurface plane:plane];
}
// Remaining required MTLDevice & MTLDeviceSPI methods from Metal.framework protocol audit
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)desc maxCommandCount:(NSUInteger)maxCount options:(MTLResourceOptions)options {
    if (!desc || !maxCount) return nil;
    VmiaGpuIcbDesc d = {
        .command_types = (uint32_t)desc.commandTypes,
        .inherit_buffers = desc.inheritBuffers ? 1u : 0u,
        .inherit_pipeline_state = desc.inheritPipelineState ? 1u : 0u,
        .max_vertex_buffer_bind_count = (uint32_t)desc.maxVertexBufferBindCount,
        .max_fragment_buffer_bind_count = (uint32_t)desc.maxFragmentBufferBindCount,
        .max_kernel_buffer_bind_count = (uint32_t)desc.maxKernelBufferBindCount,
        .max_command_count = (uint32_t)maxCount,
        .options = (uint32_t)options,
    };
    uint64_t handle = 0;
    uint32_t outC = 1;
    if (IOConnectCallMethod(_connect, VMIA_GPU_OP_CREATE_ICB, NULL, 0, &d, sizeof(d), &handle, &outC, NULL, NULL) != KERN_SUCCESS || !handle)
        return nil;
    VMIAMetalIndirectCommandBuffer *icb = [VMIAMetalIndirectCommandBuffer new];
    icb->_device = self;
    icb->_handle = (uint32_t)handle;
    icb->_options = options;
    icb->_size = maxCount;
    icb->_commandTypes = desc.commandTypes;
    icb->_inheritPipelineState = desc.inheritPipelineState;
    icb->_inheritBuffers = desc.inheritBuffers;
    return (id<MTLIndirectCommandBuffer>)icb;
}
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)desc maxCount:(NSUInteger)maxCount options:(MTLResourceOptions)options {
    (void)desc; (void)maxCount; (void)options; return nil;
}
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)type pixelFormat:(MTLPixelFormat)fmt sampleCount:(NSUInteger)sc {
    (void)type; (void)fmt; (void)sc; return MTLSizeMake(128, 128, 1);
}
- (MTLSize)sparseTileSizeWithTextureType:(MTLTextureType)type pixelFormat:(MTLPixelFormat)fmt sampleCount:(NSUInteger)sc sparsePageSize:(MTLSparsePageSize)ps {
    (void)type; (void)fmt; (void)sc; (void)ps; return MTLSizeMake(128, 128, 1);
}
- (id<MTLTexture>)newTiledTextureWithBytesNoCopy:(void *)ptr length:(NSUInteger)len descriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)off bytesPerRow:(NSUInteger)bpr {
    return [self newTiledTextureWithBytesNoCopy:ptr length:len deallocator:nil descriptor:desc offset:off bytesPerRow:bpr];
}
- (id<MTLTexture>)newTiledTextureWithBytesNoCopy:(void *)ptr length:(NSUInteger)len deallocator:(void (^)(void *, NSUInteger))dealloc descriptor:(MTLTextureDescriptor *)desc offset:(NSUInteger)off bytesPerRow:(NSUInteger)bpr {
    VMIAMetalTexture *tex = (VMIAMetalTexture *)[self newTextureWithDescriptor:desc];
    if (tex && ptr && desc && desc.width && desc.height) {
        [tex replaceRegion:MTLRegionMake2D(0, 0, desc.width, desc.height)
               mipmapLevel:0
                 withBytes:(const uint8_t *)ptr + off
               bytesPerRow:bpr];
        if (dealloc) {
            tex->_noCopyPtr = ptr;
            tex->_noCopyLen = len;
            tex->_noCopyDealloc = [dealloc copy];
        }
    } else if (dealloc && ptr) {
        dealloc(ptr, len);
    }
    return tex;
}
- (id)newIndirectArgumentBufferLayoutWithStructType:(MTLStructType *)st { (void)st; return nil; }
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)d { (void)d; return nil; }
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)d { (void)d; return nil; }
- (id)newIndirectComputeCommandEncoderWithBuffer:(id<MTLBuffer>)buf { (void)buf; return nil; }
- (id)newIndirectRenderCommandEncoderWithBuffer:(id<MTLBuffer>)buf { (void)buf; return nil; }
- (NSUInteger)singleFPConfig { return 0x3f; }
- (NSUInteger)doubleFPConfig { return 0; }
- (NSUInteger)halfFPConfig { return 0x3f; }
- (BOOL)metalAssertionsEnabled { return NO; }
- (void)setMetalAssertionsEnabled:(BOOL)enabled { (void)enabled; }
- (BOOL)supportsSampleCount:(NSUInteger)sampleCount { return [self supportsTextureSampleCount:sampleCount]; }

- (void)doesNotRecognizeSelector:(SEL)aSelector {
    vmetal_report_missing(_connect, self, aSelector);
    [super doesNotRecognizeSelector:aSelector];
}

@end
#pragma clang diagnostic pop

#if TARGET_OS_SIMULATOR
// Called by Simulator Metal while it populates its device list. Do not
// recurse into MTLCreateSystemDefaultDevice or add the device a second time.
id<MTLDevice> MTLCreateSimulatorDevice(void) {
    // A caller already in +load can enter the factory before our own +load.
    // Metal checks MTLDeviceSPI immediately on return.
    vmia_adopt_metal_protocols();
    CFMutableDictionaryRef match = IOServiceMatching("IOAccelVMIA");
    io_service_t port = match ? IOServiceGetMatchingService(MACH_PORT_NULL, match) : MACH_PORT_NULL;
    if (!port) {
        fprintf(stderr, "[VMIAMetal] IOAccelVMIA service not found\n");
        return nil;
    }
    return [[VMIAMetalDevice alloc] initWithAcceleratorPort:port];
}

// Standalone clients can also explicitly register before creating a CIContext.
int vmia_sim_metal_register(void) {
    @synchronized ([VMIAMetalDevice class]) {
        id<MTLDevice> current = MTLCreateSystemDefaultDevice();
        if (current) return [current isKindOfClass:[VMIAMetalDevice class]];
        void (*add)(id<MTLDevice>) = dlsym(RTLD_DEFAULT, "MTLAddDevice");
        if (!add) return 0;
        id<MTLDevice> device = MTLCreateSimulatorDevice();
        if (!device) return 0;
        add(device);
        return MTLCreateSystemDefaultDevice() == device;
    }
}
#endif
