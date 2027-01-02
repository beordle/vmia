// VMIASurfaceRemote: user-space com.apple.IOSurface.Remote XPC service for iOS
// guests running under VMIA.
//
// Bridges iOS 26.1's remote IOSurface XPC protocol onto standard Darwin Mach
// shared memory (xpc_shmem_create / mach_make_memory_entry_64) and Mach ports,
// enabling zero-copy cross-process IOSurface sharing between SpringBoard,
// backboardd, UIKit apps, and Metal/CoreAnimation without modifying RuntimeRoot.

#import <Foundation/Foundation.h>
#import <IOKit/IOCFSerialize.h>
#import <IOKit/IOCFUnserialize.h>
#import <dlfcn.h>
#import <errno.h>
#import <mach/mach.h>
#import <pthread.h>
#import <stdint.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>
#import <sys/mman.h>
#import <unistd.h>
#import <xpc/xpc.h>

// Private libxpc Mach send-right dictionary helpers (present in iOS libxpc.dylib).
extern void xpc_dictionary_set_mach_send(xpc_object_t xdict, const char *key, mach_port_t value);
extern mach_port_t xpc_dictionary_copy_mach_send(xpc_object_t xdict, const char *key);

// Wire protocol constants extracted from iOS 26.1 IOSurface.framework.
static const char *const kServiceName = "com.apple.IOSurface.Remote";

static const char *const kKeyMethod = "Method";
static const char *const kKeySurfaceID = "SurfaceID";
static const char *const kKeyErrorCode = "ErrorCode";
static const char *const kKeySurfaceState = "SurfaceState";
static const char *const kKeyPlaneState = "PlaneState";
static const char *const kKeyMemoryObject = "MemoryObject";
static const char *const kKeyLimits = "Limits";
static const char *const kKeyLookupID = "LookupID";
static const char *const kKeyPropertiesDictionary = "PropertiesDictionary";
static const char *const kKeyOptions = "Options";
static const char *const kKeyPlaneIndex = "PlaneIndex";
static const char *const kKeyPropertyKey = "PropertyKey";
static const char *const kKeyNewState = "NewState";
static const char *const kKeyOldState = "OldState";
static const char *const kKeyMachPort = "MachPort";
static const char *const kKeyIsInUse = "IsInUse";

enum {
    kMethodGetLimits = 0,
    kMethodCopyDebugInfo = 1,
    kMethodCreateOrLookup = 2,
    kMethodRelease = 3,
    kMethodLock = 4,
    kMethodUnlock = 5,
    kMethodGetPlaneState = 6,
    kMethodSetValue = 9,
    kMethodCopyAllValues = 10,
    kMethodRemoveValue = 11,
    kMethodRemoveAllValues = 12,
    kMethodSetPurgeable = 13,
    kMethodCreateMachPort = 14,
    kMethodIncrementUseCount = 15,
    kMethodDecrementUseCount = 16,
    kMethodIsInUse = 17,
    kMethodIncrementUseCountCat = 22,
    kMethodDecrementUseCountCat = 23,
    kMethodIsInUseCat = 24,
};

enum {
    kMaxPlanes = 20,
    kMaxDimension = 16384,
    kMaxAllocation = 256 * 1024 * 1024,
    kIOReturnSuccess = 0,
    kIOReturnBadArgument = 0xe00002c2,
    kIOReturnNoMemory = 0xe00002bd,
    kIOReturnNotFound = 0xe00002f0,
};

// Matches IOSurfaceClient + 0x30 (72 bytes copied by __ioSurfaceSyncState).
typedef struct __attribute__((packed)) {
    uint32_t flags;             // +0x00
    uint32_t surface_id;        // +0x04 (_IOSurfaceClientGetID)
    uint32_t alloc_size;        // +0x08 (_IOSurfaceClientGetAllocSize)
    uint32_t width;             // +0x0c (_IOSurfaceClientGetWidth)
    uint32_t height;            // +0x10 (_IOSurfaceClientGetHeight)
    uint32_t bytes_per_row;     // +0x14 (_IOSurfaceClientGetBytesPerRow)
    uint32_t offset;            // +0x18 (_IOSurfaceClientGetBaseAddress)
    uint32_t pixel_format;      // +0x1c (_IOSurfaceClientGetPixelFormat)
    uint32_t cache_mode;        // +0x20 (_IOSurfaceClientGetCacheMode)
    uint32_t plane_count;       // +0x24 (_IOSurfaceClientGetPlaneCount)
    uint32_t bytes_per_element; // +0x28 (_IOSurfaceClientGetBytesPerElement)
    uint32_t element_width;     // +0x2c (_IOSurfaceClientGetElementWidth)
    uint32_t element_height;    // +0x30 (_IOSurfaceClientGetElementHeight)
    uint32_t seed;              // +0x34 (_IOSurfaceClientGetSeed)
    uint32_t reserved[4];       // +0x38..0x47
} VMIASurfaceState;
_Static_assert(sizeof(VMIASurfaceState) == 0x48, "VMIASurfaceState must be 72 bytes");

// Matches IOSurfaceClient + 0x78 + plane * 0x48 (72 bytes).
typedef struct __attribute__((packed)) {
    uint16_t flags;             // +0x00 (+0x78)
    int16_t loaded_marker;      // +0x02 (+0x7a, must not be -1 when loaded)
    uint32_t width;             // +0x04 (+0x7c, _IOSurfaceClientGetWidthOfPlane)
    uint32_t height;            // +0x08 (+0x80, _IOSurfaceClientGetHeightOfPlane)
    uint32_t offset;            // +0x0c (+0x84, _IOSurfaceClientGetBaseAddressOfPlane)
    uint32_t bytes_per_row;     // +0x10 (+0x88, _IOSurfaceClientGetBytesPerRowOfPlane)
    uint32_t reserved0[5];      // +0x14..+0x27 (+0x8c..+0x9f)
    uint16_t bytes_per_element; // +0x28 (+0xa0, _IOSurfaceClientGetBytesPerElementOfPlane)
    uint8_t element_width;      // +0x2a (+0xa2, _IOSurfaceClientGetElementWidthOfPlane)
    uint8_t element_height;     // +0x2b (+0xa3, _IOSurfaceClientGetElementHeightOfPlane)
    uint32_t reserved1[7];      // +0x2c..+0x47 (+0xa4..+0xbf)
} VMIAPlaneState;
_Static_assert(sizeof(VMIAPlaneState) == 0x48, "VMIAPlaneState must be 72 bytes");

// Matches IOSurface global limits block (40 bytes copied in ___ioSurfaceConnectImpl).
typedef struct __attribute__((packed)) {
    uint32_t v[10];
} VMIASurfaceLimits;
_Static_assert(sizeof(VMIASurfaceLimits) == 0x28, "VMIASurfaceLimits must be 40 bytes");

@interface VMIASurfaceRecord : NSObject {
@public
    VMIASurfaceState state;
    VMIAPlaneState planes[kMaxPlanes];
    void *backing;
    size_t backing_size;
    mach_port_t mach_port;
    uint32_t ref_count;
    uint32_t use_count;
    uint32_t purgeable_state;
}
@property (nonatomic, strong) xpc_object_t shmem;
@property (nonatomic, strong) NSMutableDictionary *values;
@end

@implementation VMIASurfaceRecord
- (void)dealloc {
    _shmem = nil;
    if (backing && backing != MAP_FAILED && backing_size > 0) {
        munmap(backing, backing_size);
        backing = NULL;
        backing_size = 0;
    }
    if (mach_port != MACH_PORT_NULL) {
        mach_port_mod_refs(mach_task_self(), mach_port, MACH_PORT_RIGHT_RECEIVE, -1);
        mach_port = MACH_PORT_NULL;
    }
}
@end

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static NSMutableDictionary<NSNumber *, VMIASurfaceRecord *> *g_surfaces = nil;
static NSMutableDictionary<NSNumber *, NSNumber *> *g_port_to_id = nil;
static uint32_t g_next_id = 1;

static uint32_t align_up_u32(uint32_t value, uint32_t align) {
    if (align <= 1) return value;
    uint32_t mask = align - 1;
    return (value + mask) & ~mask;
}

static size_t align_up_size(size_t value, size_t align) {
    if (align <= 1) return value;
    size_t mask = align - 1;
    return (value + mask) & ~mask;
}

static uint32_t dict_u32(NSDictionary *dict, NSString *key, uint32_t fallback) {
    id val = dict[key];
    if ([val isKindOfClass:[NSNumber class]]) {
        return [(NSNumber *)val unsignedIntValue];
    }
    return fallback;
}

// IOSurface sends IOKit's binary object stream, including nested plane dictionaries.
static id decode_properties(xpc_object_t msg, const char *key) {
    size_t len = 0;
    const char *bytes = xpc_dictionary_get_data(msg, key, &len);
    if (!bytes || !len) return nil;
    return CFBridgingRelease(IOCFUnserializeBinary(bytes, len, kCFAllocatorDefault, 0, NULL));
}

static void encode_properties(xpc_object_t msg, const char *key, id obj) {
    if (!obj) return;
    NSData *data = CFBridgingRelease(IOCFSerialize((__bridge CFTypeRef)obj, kIOCFSerializeToBinary));
    if (data.length) xpc_dictionary_set_data(msg, key, data.bytes, data.length);
}

static uint32_t bytes_per_element_for_format(uint32_t fmt) {
    switch (fmt) {
        case 0x42475241: // 'BGRA'
        case 0x52474241: // 'RGBA'
        case 0x41524742: // 'ARGB'
        case 0x77333072: // 'w30r'
        case 0x52313062: // 'R10b'
        case 0x6c313072: // 'l10r'
            return 4;
        case 0x52476841: // 'RGhA' (RGBA16F)
            return 8;
        case 0x4c303038: // 'L008'
        case 0x41382020: // 'A8  '
            return 1;
        case 0x4c303136: // 'L016'
        case 0x52353635: // 'R565'
            return 2;
        default:
            return 4;
    }
}

// Compute row and storage sizes before narrowing them to the wire format.
static bool surface_layout(uint32_t width, uint32_t height, uint32_t ew, uint32_t eh, uint32_t bpe,
                           uint32_t *stride, uint32_t *size) {
    if (!ew || !eh || !bpe || width > kMaxDimension || height > kMaxDimension) return false;
    uint64_t row = (((uint64_t)width + ew - 1) / ew) * bpe;
    if (row > kMaxAllocation) return false;
    if (!*stride) *stride = align_up_u32((uint32_t)row, 16);
    if (*stride < row || *stride > kMaxAllocation) return false;
    uint64_t bytes = *stride * (((uint64_t)height + eh - 1) / eh);
    if (bytes > kMaxAllocation) return false;
    *size = (uint32_t)bytes;
    return true;
}

static VMIASurfaceRecord *create_surface_locked(NSDictionary *props) {
    uint32_t width = dict_u32(props, @"IOSurfaceWidth", 0);
    uint32_t height = dict_u32(props, @"IOSurfaceHeight", 0);
    uint32_t pixel_format = dict_u32(props, @"IOSurfacePixelFormat", 0x42475241); // 'BGRA'
    uint32_t bpe = dict_u32(props, @"IOSurfaceBytesPerElement", 0);
    if (bpe == 0) bpe = bytes_per_element_for_format(pixel_format);
    uint32_t elem_w = dict_u32(props, @"IOSurfaceElementWidth", 1);
    uint32_t elem_h = dict_u32(props, @"IOSurfaceElementHeight", 1);
    uint32_t bpr = dict_u32(props, @"IOSurfaceBytesPerRow", 0);
    uint32_t alloc_size = dict_u32(props, @"IOSurfaceAllocSize", 0);
    uint32_t cache_mode = dict_u32(props, @"IOSurfaceCacheMode", 0);

    NSArray *plane_infos = [props[@"IOSurfacePlaneInfo"] isKindOfClass:[NSArray class]]
                               ? props[@"IOSurfacePlaneInfo"]
                               : nil;
    if (plane_infos.count > kMaxPlanes || alloc_size > kMaxAllocation ||
        width > kMaxDimension || height > kMaxDimension) return nil;
    uint32_t plane_count = (uint32_t)plane_infos.count;

    VMIASurfaceRecord *rec = [[VMIASurfaceRecord alloc] init];
    rec.values = [NSMutableDictionary dictionary];

    uint32_t computed_size = 0;
    if (plane_count > 0) {
        uint32_t cur_off = 0;
        for (uint32_t i = 0; i < plane_count; i++) {
            NSDictionary *pi = [plane_infos[i] isKindOfClass:[NSDictionary class]] ? plane_infos[i] : @{};
            uint32_t pw = dict_u32(pi, @"IOSurfacePlaneWidth", width);
            uint32_t ph = dict_u32(pi, @"IOSurfacePlaneHeight", height);
            uint32_t pew = dict_u32(pi, @"IOSurfacePlaneElementWidth", 1);
            uint32_t peh = dict_u32(pi, @"IOSurfacePlaneElementHeight", 1);
            uint32_t pbpe = dict_u32(pi, @"IOSurfacePlaneBytesPerElement", bpe);
            uint32_t pbpr = dict_u32(pi, @"IOSurfacePlaneBytesPerRow", 0);
            uint32_t required;
            if (!surface_layout(pw, ph, pew, peh, pbpe, &pbpr, &required)) return nil;
            uint32_t poff = dict_u32(pi, @"IOSurfacePlaneOffset", cur_off);
            uint32_t psize = dict_u32(pi, @"IOSurfacePlaneSize", required);
            if (psize < required || poff > kMaxAllocation || psize > kMaxAllocation - poff) return nil;
            VMIAPlaneState *ps = &rec->planes[i];
            memset(ps, 0, sizeof(*ps));
            ps->loaded_marker = 0;
            ps->width = pw;
            ps->height = ph;
            ps->offset = poff;
            ps->bytes_per_row = pbpr;
            ps->bytes_per_element = (uint16_t)pbpe;
            ps->element_width = (uint8_t)pew;
            ps->element_height = (uint8_t)peh;
            uint32_t end = poff + psize;
            if (end > computed_size) computed_size = end;
            cur_off = align_up_u32(end, 64);
        }
        if (width == 0) width = rec->planes[0].width;
        if (height == 0) height = rec->planes[0].height;
        if (bpr == 0) bpr = rec->planes[0].bytes_per_row;
    } else if (!surface_layout(width, height, elem_w, elem_h, bpe, &bpr, &computed_size)) {
        return nil;
    }

    if (alloc_size < computed_size) alloc_size = computed_size;
    if (alloc_size < 4096) alloc_size = 4096;

    int raw_pg = getpagesize();
    size_t page_sz = (raw_pg >= 4096 && raw_pg <= 65536 && (raw_pg & (raw_pg - 1)) == 0)
                         ? (size_t)raw_pg
                         : 16384;
    size_t map_sz = align_up_size((size_t)alloc_size, page_sz);

    void *mem = mmap(NULL, map_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANON, -1, 0);
    if (mem == MAP_FAILED) {
        fprintf(stderr, "VMIASurfaceRemote: mmap(%zu) failed errno=%d raw_pg=%d alloc=%u w=%u h=%u\n",
                map_sz, errno, raw_pg, alloc_size, width, height);
        return nil;
    }

    xpc_object_t shmem = xpc_shmem_create(mem, map_sz);
    if (!shmem) {
        fprintf(stderr, "VMIASurfaceRemote: xpc_shmem_create(%zu) failed raw_pg=%d\n", map_sz, raw_pg);
        munmap(mem, map_sz);
        return nil;
    }

    uint32_t sid = g_next_id++;
    if (sid <= 10) {
        fprintf(stderr, "VMIASurfaceRemote: created sid=%u %ux%u bpr=%u map=%zu raw_pg=%d\n",
                sid, width, height, bpr, map_sz, raw_pg);
    }
    rec->backing = mem;
    rec->backing_size = map_sz;
    rec.shmem = shmem;
    rec->mach_port = MACH_PORT_NULL;
    rec->ref_count = 1;
    rec->use_count = 0;
    rec->purgeable_state = 0;

    memset(&rec->state, 0, sizeof(rec->state));
    rec->state.surface_id = sid;
    rec->state.alloc_size = (uint32_t)map_sz;
    rec->state.width = width;
    rec->state.height = height;
    rec->state.bytes_per_row = bpr;
    rec->state.offset = 0;
    rec->state.pixel_format = pixel_format;
    rec->state.cache_mode = cache_mode;
    rec->state.plane_count = plane_count;
    rec->state.bytes_per_element = bpe;
    rec->state.element_width = elem_w;
    rec->state.element_height = elem_h;
    rec->state.seed = 1;

    g_surfaces[@(sid)] = rec;
    return rec;
}

static void handle_message(xpc_connection_t peer, xpc_object_t req) {
    xpc_object_t reply = xpc_dictionary_create_reply(req);
    if (!reply) return;

    uint64_t method = xpc_dictionary_get_uint64(req, kKeyMethod);
    uint32_t surface_id = (uint32_t)xpc_dictionary_get_uint64(req, kKeySurfaceID);

    @autoreleasepool {
        pthread_mutex_lock(&g_lock);

        switch (method) {
            case kMethodGetLimits: {
                VMIASurfaceLimits lim;
                lim.v[0] = kMaxDimension;     // misc/width limit
                lim.v[1] = 15;        // alignment - 1 -> 16 bytes
                lim.v[2] = 15;        // alignment - 1 -> 16 bytes
                lim.v[3] = kMaxDimension;     // max width
                lim.v[4] = kMaxDimension;     // max width/height
                lim.v[5] = kMaxAllocation; // max bytes per row / alloc size (256 MiB)
                lim.v[6] = kMaxDimension;
                lim.v[7] = kMaxDimension;
                lim.v[8] = kMaxAllocation;
                lim.v[9] = 15;
                xpc_dictionary_set_data(reply, kKeyLimits, &lim, sizeof(lim));
                xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnSuccess);
                break;
            }

            case kMethodCreateOrLookup: {
                VMIASurfaceRecord *rec = nil;
                uint64_t lookup_id = xpc_dictionary_get_uint64(req, kKeyLookupID);
                mach_port_t lookup_port = xpc_dictionary_copy_mach_send(req, kKeyMachPort);

                if (lookup_port != MACH_PORT_NULL) {
                    NSNumber *mapped = g_port_to_id[@(lookup_port)];
                    if (mapped) {
                        rec = g_surfaces[mapped];
                        if (rec) rec->ref_count++;
                    }
                    mach_port_deallocate(mach_task_self(), lookup_port);
                } else if (lookup_id != 0) {
                    rec = g_surfaces[@((uint32_t)lookup_id)];
                    if (rec) rec->ref_count++;
                } else {
                    id props_obj = decode_properties(req, kKeyPropertiesDictionary);
                    if (![props_obj isKindOfClass:[NSDictionary class]]) {
                        xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnBadArgument);
                        break;
                    }
                    rec = create_surface_locked(props_obj);
                }

                if (rec && rec.shmem) {
                    xpc_dictionary_set_value(reply, kKeyMemoryObject, rec.shmem);
                    xpc_dictionary_set_data(reply, kKeySurfaceState, &rec->state, sizeof(rec->state));
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnSuccess);
                } else {
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnNotFound);
                }
                break;
            }

            case kMethodRelease: {
                VMIASurfaceRecord *rec = g_surfaces[@(surface_id)];
                if (rec && rec->ref_count > 0) {
                    rec->ref_count--;
                    // Keep record alive while any Mach port references it or ref_count > 0.
                    if (rec->ref_count == 0 && rec->mach_port == MACH_PORT_NULL) {
                        [g_surfaces removeObjectForKey:@(surface_id)];
                    }
                }
                xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnSuccess);
                break;
            }

            case kMethodLock: {
                VMIASurfaceRecord *rec = g_surfaces[@(surface_id)];
                if (rec) {
                    uint64_t opts = xpc_dictionary_get_uint64(req, kKeyOptions);
                    if ((opts & 1) == 0) { // not kIOSurfaceLockReadOnly
                        rec->state.seed++;
                    }
                    xpc_dictionary_set_data(reply, kKeySurfaceState, &rec->state, sizeof(rec->state));
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnSuccess);
                } else {
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnNotFound);
                }
                break;
            }

            case kMethodUnlock: {
                VMIASurfaceRecord *rec = g_surfaces[@(surface_id)];
                if (rec) {
                    xpc_dictionary_set_data(reply, kKeySurfaceState, &rec->state, sizeof(rec->state));
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnSuccess);
                } else {
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnNotFound);
                }
                break;
            }

            case kMethodGetPlaneState: {
                VMIASurfaceRecord *rec = g_surfaces[@(surface_id)];
                uint64_t plane_idx = xpc_dictionary_get_uint64(req, kKeyPlaneIndex);
                if (rec && plane_idx < kMaxPlanes) {
                    VMIAPlaneState ps = rec->planes[plane_idx];
                    if (rec->state.plane_count == 0 && plane_idx == 0) {
                        memset(&ps, 0, sizeof(ps));
                        ps.loaded_marker = 0;
                        ps.width = rec->state.width;
                        ps.height = rec->state.height;
                        ps.bytes_per_row = rec->state.bytes_per_row;
                        ps.offset = rec->state.offset;
                        ps.bytes_per_element = rec->state.bytes_per_element;
                        ps.element_width = rec->state.element_width;
                        ps.element_height = rec->state.element_height;
                    }
                    xpc_dictionary_set_data(reply, kKeyPlaneState, &ps, sizeof(ps));
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnSuccess);
                } else {
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnNotFound);
                }
                break;
            }

            case kMethodSetValue: {
                VMIASurfaceRecord *rec = g_surfaces[@(surface_id)];
                if (rec) {
                    const char *pkey = xpc_dictionary_get_string(req, kKeyPropertyKey);
                    id val = decode_properties(req, kKeyPropertiesDictionary);
                    if (pkey && val) {
                        rec.values[[NSString stringWithUTF8String:pkey]] = val;
                    } else if (!pkey && [val isKindOfClass:[NSDictionary class]]) {
                        [rec.values addEntriesFromDictionary:(NSDictionary *)val];
                    }
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnSuccess);
                } else {
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnNotFound);
                }
                break;
            }

            case kMethodCopyAllValues: {
                VMIASurfaceRecord *rec = g_surfaces[@(surface_id)];
                if (rec) {
                    const char *pkey = xpc_dictionary_get_string(req, kKeyPropertyKey);
                    if (pkey) {
                        id val = rec.values[[NSString stringWithUTF8String:pkey]];
                        if (val) encode_properties(reply, kKeyPropertiesDictionary, val);
                    } else if (rec.values.count > 0) {
                        encode_properties(reply, kKeyPropertiesDictionary, rec.values);
                    }
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnSuccess);
                } else {
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnNotFound);
                }
                break;
            }

            case kMethodRemoveValue: {
                VMIASurfaceRecord *rec = g_surfaces[@(surface_id)];
                if (rec) {
                    const char *pkey = xpc_dictionary_get_string(req, kKeyPropertyKey);
                    if (pkey) [rec.values removeObjectForKey:[NSString stringWithUTF8String:pkey]];
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnSuccess);
                } else {
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnNotFound);
                }
                break;
            }

            case kMethodRemoveAllValues: {
                VMIASurfaceRecord *rec = g_surfaces[@(surface_id)];
                if (rec) {
                    [rec.values removeAllObjects];
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnSuccess);
                } else {
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnNotFound);
                }
                break;
            }

            case kMethodSetPurgeable: {
                VMIASurfaceRecord *rec = g_surfaces[@(surface_id)];
                if (rec) {
                    uint32_t old_state = rec->purgeable_state;
                    uint32_t new_state = (uint32_t)xpc_dictionary_get_uint64(req, kKeyNewState);
                    if (new_state != 3) { // kIOSurfacePurgeableKeepCurrent
                        rec->purgeable_state = new_state;
                    }
                    xpc_dictionary_set_uint64(reply, kKeyOldState, old_state);
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnSuccess);
                } else {
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnNotFound);
                }
                break;
            }

            case kMethodCreateMachPort: {
                VMIASurfaceRecord *rec = g_surfaces[@(surface_id)];
                if (rec) {
                    if (rec->mach_port == MACH_PORT_NULL) {
                        mach_port_t port = MACH_PORT_NULL;
                        kern_return_t kr = mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port);
                        if (kr == KERN_SUCCESS) {
                            kr = mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND);
                        }
                        if (kr == KERN_SUCCESS) {
                            rec->mach_port = port;
                            g_port_to_id[@(port)] = @(surface_id);
                        }
                    }
                    if (rec->mach_port != MACH_PORT_NULL) {
                        xpc_dictionary_set_mach_send(reply, kKeyMachPort, rec->mach_port);
                        xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnSuccess);
                    } else {
                        xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnNoMemory);
                    }
                } else {
                    xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnNotFound);
                }
                break;
            }

            case kMethodIncrementUseCount:
            case kMethodIncrementUseCountCat: {
                VMIASurfaceRecord *rec = g_surfaces[@(surface_id)];
                if (rec) rec->use_count++;
                xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnSuccess);
                break;
            }

            case kMethodDecrementUseCount:
            case kMethodDecrementUseCountCat: {
                VMIASurfaceRecord *rec = g_surfaces[@(surface_id)];
                if (rec && rec->use_count > 0) rec->use_count--;
                xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnSuccess);
                break;
            }

            case kMethodIsInUse:
            case kMethodIsInUseCat: {
                VMIASurfaceRecord *rec = g_surfaces[@(surface_id)];
                bool in_use = (rec && rec->use_count > 0);
                xpc_dictionary_set_bool(reply, kKeyIsInUse, in_use);
                xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnSuccess);
                break;
            }

            default: {
                xpc_dictionary_set_uint64(reply, kKeyErrorCode, kIOReturnSuccess);
                break;
            }
        }

        pthread_mutex_unlock(&g_lock);
    }

    xpc_connection_send_message(peer, reply);
}

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    // Keep the listener alive after the setup pool drains and dispatch takes over.
    __attribute__((objc_precise_lifetime)) xpc_connection_t listener;
    @autoreleasepool {
        g_surfaces = [NSMutableDictionary dictionary];
        g_port_to_id = [NSMutableDictionary dictionary];

        dispatch_queue_t q = dispatch_queue_create("com.vmia.iosurface.remote", DISPATCH_QUEUE_SERIAL);
        typedef xpc_connection_t (*create_mach_service_fn)(
            const char *name, dispatch_queue_t targetq, uint64_t flags);
        create_mach_service_fn create_mach_service =
            (create_mach_service_fn)dlsym(RTLD_DEFAULT, "xpc_connection_create_mach_service");
        if (!create_mach_service) {
            fprintf(stderr, "VMIASurfaceRemote: xpc_connection_create_mach_service not found\n");
            return 1;
        }
        listener = create_mach_service(
            kServiceName, q, XPC_CONNECTION_MACH_SERVICE_LISTENER);
        if (!listener) {
            fprintf(stderr, "VMIASurfaceRemote: failed to create mach service %s\n", kServiceName);
            return 1;
        }

        // IOSurface connects using the Simulator-to-host XPC wire format. Accepted
        // peers inherit the listener's mode when libxpc handles the handshake.
        void (*enable_sim2host)(xpc_connection_t) = dlsym(RTLD_DEFAULT, "xpc_connection_enable_sim2host_4sim");
        if (enable_sim2host) enable_sim2host(listener);

        xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
            if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
            xpc_connection_set_target_queue(peer, q);
            xpc_connection_set_event_handler(peer, ^(xpc_object_t event) {
                if (xpc_get_type(event) == XPC_TYPE_DICTIONARY) {
                    handle_message(peer, event);
                }
            });
            xpc_connection_resume(peer);
        });

        xpc_connection_resume(listener);
        fprintf(stderr, "VMIASurfaceRemote: listening on %s (pid=%d)\n", kServiceName, getpid());
        fflush(stderr);
    }

    dispatch_main();
    return 0;
}
