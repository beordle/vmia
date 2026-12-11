// VMIACamera: macOS CoreMediaIO DAL virtual camera plugin.
//
// Exposes a virtual 1280x720@30fps BGRA camera ("VMIA Virtual Camera") to CoreMediaIO /
// AVFoundation clients while isolating the host's physical camera.
// Built as VMIACamera.plugin (installed at /Library/CoreMediaIO/Plug-Ins/DAL/VMIACamera.plugin).

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreMediaIO/CMIOHardwarePlugIn.h>
#include <CoreVideo/CoreVideo.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>

enum {
    kCamWidth = 1280,
    kCamHeight = 720,
    kCamFps = 30,
    kCamQueueCapacity = 8,
};

typedef struct {
    const CMIOHardwarePlugInInterface *vtbl;
    UInt32 ref_count;
    pthread_mutex_t lock;

    CMIOObjectID plugin_id;
    CMIOObjectID device_id;
    CMIOObjectID stream_id;

    int streaming;
    uint64_t frame_seq;
    CMSimpleQueueRef queue;
    CMIODeviceStreamQueueAlteredProc queue_altered_cb;
    void *queue_altered_refcon;
    dispatch_queue_t timer_queue;
    dispatch_source_t timer;
    CMVideoFormatDescriptionRef format_desc;
} VmiaCameraPlugIn;

static VmiaCameraPlugIn g_cam;

// ============================================================================
// Frame Generation (1280x720 BGRA test pattern when no host camera feed is attached)
// ============================================================================

static void emit_frame(VmiaCameraPlugIn *c) {
    pthread_mutex_lock(&c->lock);
    if (!c->streaming || !c->queue || !c->format_desc) {
        pthread_mutex_unlock(&c->lock);
        return;
    }
    if (CMSimpleQueueGetCount(c->queue) >= kCamQueueCapacity - 1) {
        pthread_mutex_unlock(&c->lock);
        return;
    }
    uint64_t seq = ++c->frame_seq;
    CMVideoFormatDescriptionRef fmt = (CMVideoFormatDescriptionRef)CFRetain(c->format_desc);
    CMSimpleQueueRef queue = c->queue;
    CMIODeviceStreamQueueAlteredProc cb = c->queue_altered_cb;
    void *refcon = c->queue_altered_refcon;
    CMIOObjectID stream_id = c->stream_id;
    pthread_mutex_unlock(&c->lock);

    CVPixelBufferRef pb = NULL;
    if (CVPixelBufferCreate(kCFAllocatorDefault, kCamWidth, kCamHeight, kCVPixelFormatType_32BGRA, NULL, &pb) != kCVReturnSuccess || !pb) {
        CFRelease(fmt);
        return;
    }
    if (CVPixelBufferLockBaseAddress(pb, 0) == kCVReturnSuccess) {
        uint8_t *base = (uint8_t *)CVPixelBufferGetBaseAddress(pb);
        size_t stride = CVPixelBufferGetBytesPerRow(pb);
        uint8_t shade = (uint8_t)(40 + ((seq * 2) % 40));
        for (int y = 0; y < kCamHeight; ++y) {
            uint8_t *row = base + (size_t)y * stride;
            for (int x = 0; x < kCamWidth; ++x) {
                row[x * 4 + 0] = shade;       // B
                row[x * 4 + 1] = (uint8_t)(shade + 12); // G
                row[x * 4 + 2] = 32;          // R
                row[x * 4 + 3] = 255;         // A
            }
        }
        CVPixelBufferUnlockBaseAddress(pb, 0);
    }

    CMSampleTimingInfo timing = {
        .duration = CMTimeMake(1, kCamFps),
        .presentationTimeStamp = CMTimeMake((int64_t)seq, kCamFps),
        .decodeTimeStamp = kCMTimeInvalid,
    };
    CMSampleBufferRef sample = NULL;
    OSStatus err = CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pb, true, NULL, NULL, fmt, &timing, &sample);
    CVPixelBufferRelease(pb);
    CFRelease(fmt);
    if (err != noErr || !sample) return;

    if (CMSimpleQueueEnqueue(queue, sample) == noErr) {
        if (cb) cb(stream_id, sample, refcon);
    } else {
        CFRelease(sample);
    }
}

static void stop_timer_locked(VmiaCameraPlugIn *c) {
    c->streaming = 0;
    if (c->timer) {
        dispatch_source_cancel(c->timer);
        dispatch_release(c->timer);
        c->timer = NULL;
    }
}

// ============================================================================
// COM IUnknown
// ============================================================================

static HRESULT cam_query_interface(void *self, REFIID uuid, LPVOID *interface) {
    if (!self || !interface) return kCMIOHardwareIllegalOperationError;
    CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, uuid);
    if (!req) return E_NOINTERFACE;
    int match = CFEqual(req, IUnknownUUID) || CFEqual(req, kCMIOHardwarePlugInInterfaceID);
    CFRelease(req);
    if (!match) {
        *interface = NULL;
        return E_NOINTERFACE;
    }
    VmiaCameraPlugIn *c = (VmiaCameraPlugIn *)self;
    __sync_fetch_and_add(&c->ref_count, 1);
    *interface = c;
    return S_OK;
}

static ULONG cam_add_ref(void *self) {
    VmiaCameraPlugIn *c = (VmiaCameraPlugIn *)self;
    return c ? __sync_add_and_fetch(&c->ref_count, 1) : 0;
}

static ULONG cam_release(void *self) {
    VmiaCameraPlugIn *c = (VmiaCameraPlugIn *)self;
    if (!c) return 0;
    UInt32 prev = __sync_fetch_and_sub(&c->ref_count, 1);
    return prev > 0 ? prev - 1 : 0;
}

// ============================================================================
// Lifecycle
// ============================================================================

static OSStatus cam_initialize_with_object_id(CMIOHardwarePlugInRef self, CMIOObjectID objectID) {
    VmiaCameraPlugIn *c = (VmiaCameraPlugIn *)self;
    if (!c) return kCMIOHardwareIllegalOperationError;
    pthread_mutex_lock(&c->lock);
    c->plugin_id = objectID;
    if (!c->format_desc) {
        (void)CMVideoFormatDescriptionCreate(kCFAllocatorDefault, kCVPixelFormatType_32BGRA,
                                             kCamWidth, kCamHeight, NULL, &c->format_desc);
    }
    if (!c->device_id) {
        OSStatus err = CMIOObjectCreate(self, kCMIOObjectSystemObject, kCMIODeviceClassID, &c->device_id);
        if (err == kCMIOHardwareNoError && c->device_id) {
            (void)CMIOObjectCreate(self, c->device_id, kCMIOStreamClassID, &c->stream_id);
            CMIOObjectID devs[1] = {c->device_id};
            (void)CMIOObjectsPublishedAndDied(self, kCMIOObjectSystemObject, 1, devs, 0, NULL);
            if (c->stream_id) {
                CMIOObjectID streams[1] = {c->stream_id};
                (void)CMIOObjectsPublishedAndDied(self, c->device_id, 1, streams, 0, NULL);
            }
        }
    }
    pthread_mutex_unlock(&c->lock);
    return kCMIOHardwareNoError;
}

static OSStatus cam_initialize(CMIOHardwarePlugInRef self) {
    return cam_initialize_with_object_id(self, kCMIOObjectUnknown);
}

static OSStatus cam_teardown(CMIOHardwarePlugInRef self) {
    VmiaCameraPlugIn *c = (VmiaCameraPlugIn *)self;
    if (!c) return kCMIOHardwareIllegalOperationError;
    pthread_mutex_lock(&c->lock);
    stop_timer_locked(c);
    if (c->queue) {
        CFRelease(c->queue);
        c->queue = NULL;
    }
    if (c->format_desc) {
        CFRelease(c->format_desc);
        c->format_desc = NULL;
    }
    pthread_mutex_unlock(&c->lock);
    return kCMIOHardwareNoError;
}

static void cam_object_show(CMIOHardwarePlugInRef self, CMIOObjectID objectID) {
    (void)self; (void)objectID;
}

// ============================================================================
// Properties
// ============================================================================

static Boolean cam_has_property(CMIOHardwarePlugInRef self, CMIOObjectID objectID,
                                const CMIOObjectPropertyAddress *address) {
    VmiaCameraPlugIn *c = (VmiaCameraPlugIn *)self;
    if (!c || !address) return false;
    CMIOObjectPropertySelector sel = address->mSelector;

    if (objectID == c->plugin_id) {
        return sel == kCMIOObjectPropertyName || sel == kCMIOObjectPropertyOwnedObjects;
    }
    if (objectID == c->device_id) {
        switch (sel) {
        case kCMIOObjectPropertyName:
        case kCMIOObjectPropertyManufacturer:
        case kCMIOObjectPropertyOwnedObjects:
        case kCMIODevicePropertyDeviceUID:
        case kCMIODevicePropertyModelUID:
        case kCMIODevicePropertyTransportType:
        case kCMIODevicePropertyDeviceIsAlive:
        case kCMIODevicePropertyDeviceHasChanged:
        case kCMIODevicePropertyDeviceIsRunning:
        case kCMIODevicePropertyDeviceIsRunningSomewhere:
        case kCMIODevicePropertyDeviceCanBeDefaultDevice:
        case kCMIODevicePropertyHogMode:
        case kCMIODevicePropertyLatency:
        case kCMIODevicePropertyStreams:
        case kCMIODevicePropertyExcludeNonDALAccess:
            return true;
        default:
            return false;
        }
    }
    if (objectID == c->stream_id) {
        switch (sel) {
        case kCMIOObjectPropertyName:
        case kCMIOStreamPropertyDirection:
        case kCMIOStreamPropertyTerminalType:
        case kCMIOStreamPropertyStartingChannel:
        case kCMIOStreamPropertyLatency:
        case kCMIOStreamPropertyFormatDescription:
        case kCMIOStreamPropertyFormatDescriptions:
        case kCMIOStreamPropertyFrameRate:
        case kCMIOStreamPropertyFrameRates:
        case kCMIOStreamPropertyMinimumFrameRate:
        case kCMIOStreamPropertyFrameRateRanges:
            return true;
        default:
            return false;
        }
    }
    return false;
}

static OSStatus cam_is_property_settable(CMIOHardwarePlugInRef self, CMIOObjectID objectID,
                                         const CMIOObjectPropertyAddress *address, Boolean *isSettable) {
    (void)self; (void)objectID; (void)address;
    if (!isSettable) return kCMIOHardwareIllegalOperationError;
    *isSettable = false;
    return kCMIOHardwareNoError;
}

static OSStatus cam_get_property_data_size(CMIOHardwarePlugInRef self, CMIOObjectID objectID,
                                           const CMIOObjectPropertyAddress *address,
                                           UInt32 qualifierDataSize, const void *qualifierData, UInt32 *dataSize) {
    (void)qualifierDataSize; (void)qualifierData;
    VmiaCameraPlugIn *c = (VmiaCameraPlugIn *)self;
    if (!c || !address || !dataSize) return kCMIOHardwareIllegalOperationError;
    CMIOObjectPropertySelector sel = address->mSelector;

    if (objectID == c->plugin_id) {
        if (sel == kCMIOObjectPropertyName) { *dataSize = sizeof(CFStringRef); return kCMIOHardwareNoError; }
        if (sel == kCMIOObjectPropertyOwnedObjects) { *dataSize = sizeof(CMIOObjectID); return kCMIOHardwareNoError; }
        return kCMIOHardwareUnknownPropertyError;
    }
    if (objectID == c->device_id) {
        switch (sel) {
        case kCMIOObjectPropertyName:
        case kCMIOObjectPropertyManufacturer:
        case kCMIODevicePropertyDeviceUID:
        case kCMIODevicePropertyModelUID:
            *dataSize = sizeof(CFStringRef);
            return kCMIOHardwareNoError;
        case kCMIOObjectPropertyOwnedObjects:
        case kCMIODevicePropertyStreams:
            *dataSize = address->mScope == kCMIODevicePropertyScopeOutput ? 0 : sizeof(CMIOObjectID);
            return kCMIOHardwareNoError;
        case kCMIODevicePropertyHogMode:
            *dataSize = sizeof(pid_t);
            return kCMIOHardwareNoError;
        case kCMIODevicePropertyTransportType:
        case kCMIODevicePropertyDeviceIsAlive:
        case kCMIODevicePropertyDeviceHasChanged:
        case kCMIODevicePropertyDeviceIsRunning:
        case kCMIODevicePropertyDeviceIsRunningSomewhere:
        case kCMIODevicePropertyDeviceCanBeDefaultDevice:
        case kCMIODevicePropertyLatency:
        case kCMIODevicePropertyExcludeNonDALAccess:
            *dataSize = sizeof(UInt32);
            return kCMIOHardwareNoError;
        default:
            return kCMIOHardwareUnknownPropertyError;
        }
    }
    if (objectID == c->stream_id) {
        switch (sel) {
        case kCMIOObjectPropertyName:
            *dataSize = sizeof(CFStringRef);
            return kCMIOHardwareNoError;
        case kCMIOStreamPropertyDirection:
        case kCMIOStreamPropertyTerminalType:
        case kCMIOStreamPropertyStartingChannel:
        case kCMIOStreamPropertyLatency:
            *dataSize = sizeof(UInt32);
            return kCMIOHardwareNoError;
        case kCMIOStreamPropertyFormatDescription:
            *dataSize = sizeof(CMFormatDescriptionRef);
            return kCMIOHardwareNoError;
        case kCMIOStreamPropertyFormatDescriptions:
            *dataSize = sizeof(CFArrayRef);
            return kCMIOHardwareNoError;
        case kCMIOStreamPropertyFrameRate:
        case kCMIOStreamPropertyFrameRates:
        case kCMIOStreamPropertyMinimumFrameRate:
            *dataSize = sizeof(Float64);
            return kCMIOHardwareNoError;
        case kCMIOStreamPropertyFrameRateRanges:
            *dataSize = sizeof(AudioValueRange);
            return kCMIOHardwareNoError;
        default:
            return kCMIOHardwareUnknownPropertyError;
        }
    }
    return kCMIOHardwareBadObjectError;
}

static OSStatus cam_get_property_data(CMIOHardwarePlugInRef self, CMIOObjectID objectID,
                                      const CMIOObjectPropertyAddress *address,
                                      UInt32 qualifierDataSize, const void *qualifierData,
                                      UInt32 dataSize, UInt32 *dataUsed, void *data) {
    (void)qualifierDataSize; (void)qualifierData;
    VmiaCameraPlugIn *c = (VmiaCameraPlugIn *)self;
    if (!c || !address || !dataUsed || !data) return kCMIOHardwareIllegalOperationError;
    CMIOObjectPropertySelector sel = address->mSelector;

    if (objectID == c->plugin_id) {
        if (sel == kCMIOObjectPropertyName && dataSize >= sizeof(CFStringRef)) {
            *(CFStringRef *)data = CFSTR("VMIA Virtual Camera Plug-In");
            *dataUsed = sizeof(CFStringRef);
            return kCMIOHardwareNoError;
        }
        if (sel == kCMIOObjectPropertyOwnedObjects && dataSize >= sizeof(CMIOObjectID)) {
            *(CMIOObjectID *)data = c->device_id;
            *dataUsed = sizeof(CMIOObjectID);
            return kCMIOHardwareNoError;
        }
        return kCMIOHardwareUnknownPropertyError;
    }
    if (objectID == c->device_id) {
        switch (sel) {
        case kCMIOObjectPropertyName:
            *(CFStringRef *)data = CFSTR("VMIA Virtual Camera");
            *dataUsed = sizeof(CFStringRef);
            return kCMIOHardwareNoError;
        case kCMIOObjectPropertyManufacturer:
            *(CFStringRef *)data = CFSTR("VMIA");
            *dataUsed = sizeof(CFStringRef);
            return kCMIOHardwareNoError;
        case kCMIODevicePropertyDeviceUID:
            *(CFStringRef *)data = CFSTR("VMIACameraDevice");
            *dataUsed = sizeof(CFStringRef);
            return kCMIOHardwareNoError;
        case kCMIODevicePropertyModelUID:
            *(CFStringRef *)data = CFSTR("VMIACameraModel");
            *dataUsed = sizeof(CFStringRef);
            return kCMIOHardwareNoError;
        case kCMIOObjectPropertyOwnedObjects:
        case kCMIODevicePropertyStreams:
            if (address->mScope == kCMIODevicePropertyScopeOutput || dataSize < sizeof(CMIOObjectID)) {
                *dataUsed = 0;
            } else {
                *(CMIOObjectID *)data = c->stream_id;
                *dataUsed = sizeof(CMIOObjectID);
            }
            return kCMIOHardwareNoError;
        case kCMIODevicePropertyTransportType:
            *(UInt32 *)data = kAudioDeviceTransportTypeVirtual;
            *dataUsed = sizeof(UInt32);
            return kCMIOHardwareNoError;
        case kCMIODevicePropertyDeviceIsAlive:
        case kCMIODevicePropertyDeviceCanBeDefaultDevice:
            *(UInt32 *)data = 1;
            *dataUsed = sizeof(UInt32);
            return kCMIOHardwareNoError;
        case kCMIODevicePropertyDeviceIsRunning:
        case kCMIODevicePropertyDeviceIsRunningSomewhere:
            pthread_mutex_lock(&c->lock);
            *(UInt32 *)data = c->streaming ? 1u : 0u;
            pthread_mutex_unlock(&c->lock);
            *dataUsed = sizeof(UInt32);
            return kCMIOHardwareNoError;
        case kCMIODevicePropertyDeviceHasChanged:
        case kCMIODevicePropertyLatency:
        case kCMIODevicePropertyExcludeNonDALAccess:
            *(UInt32 *)data = 0;
            *dataUsed = sizeof(UInt32);
            return kCMIOHardwareNoError;
        case kCMIODevicePropertyHogMode:
            *(pid_t *)data = -1;
            *dataUsed = sizeof(pid_t);
            return kCMIOHardwareNoError;
        default:
            return kCMIOHardwareUnknownPropertyError;
        }
    }
    if (objectID == c->stream_id) {
        switch (sel) {
        case kCMIOObjectPropertyName:
            *(CFStringRef *)data = CFSTR("VMIA Virtual Camera Stream");
            *dataUsed = sizeof(CFStringRef);
            return kCMIOHardwareNoError;
        case kCMIOStreamPropertyDirection:
            *(UInt32 *)data = 1; // input (capture)
            *dataUsed = sizeof(UInt32);
            return kCMIOHardwareNoError;
        case kCMIOStreamPropertyTerminalType:
            *(UInt32 *)data = 0x0200u; // INPUT_UNDEFINED
            *dataUsed = sizeof(UInt32);
            return kCMIOHardwareNoError;
        case kCMIOStreamPropertyStartingChannel:
            *(UInt32 *)data = 1;
            *dataUsed = sizeof(UInt32);
            return kCMIOHardwareNoError;
        case kCMIOStreamPropertyLatency:
            *(UInt32 *)data = 0;
            *dataUsed = sizeof(UInt32);
            return kCMIOHardwareNoError;
        case kCMIOStreamPropertyFormatDescription:
            *(CMFormatDescriptionRef *)data = c->format_desc ? (CMFormatDescriptionRef)CFRetain(c->format_desc) : NULL;
            *dataUsed = sizeof(CMFormatDescriptionRef);
            return kCMIOHardwareNoError;
        case kCMIOStreamPropertyFormatDescriptions: {
            const void *vals[1] = {c->format_desc};
            *(CFArrayRef *)data = CFArrayCreate(kCFAllocatorDefault, vals, c->format_desc ? 1 : 0, &kCFTypeArrayCallBacks);
            *dataUsed = sizeof(CFArrayRef);
            return kCMIOHardwareNoError;
        }
        case kCMIOStreamPropertyFrameRate:
        case kCMIOStreamPropertyFrameRates:
        case kCMIOStreamPropertyMinimumFrameRate:
            *(Float64 *)data = (Float64)kCamFps;
            *dataUsed = sizeof(Float64);
            return kCMIOHardwareNoError;
        case kCMIOStreamPropertyFrameRateRanges: {
            AudioValueRange r = {.mMinimum = (Float64)kCamFps, .mMaximum = (Float64)kCamFps};
            *(AudioValueRange *)data = r;
            *dataUsed = sizeof(AudioValueRange);
            return kCMIOHardwareNoError;
        }
        default:
            return kCMIOHardwareUnknownPropertyError;
        }
    }
    return kCMIOHardwareBadObjectError;
}

static OSStatus cam_set_property_data(CMIOHardwarePlugInRef self, CMIOObjectID objectID,
                                      const CMIOObjectPropertyAddress *address,
                                      UInt32 qualifierDataSize, const void *qualifierData,
                                      UInt32 dataSize, const void *data) {
    (void)self; (void)objectID; (void)address; (void)qualifierDataSize; (void)qualifierData; (void)dataSize; (void)data;
    return kCMIOHardwareUnsupportedOperationError;
}

// ============================================================================
// Device & Stream Operations
// ============================================================================

static OSStatus cam_device_suspend(CMIOHardwarePlugInRef self, CMIODeviceID device) {
    (void)self; (void)device;
    return kCMIOHardwareNoError;
}

static OSStatus cam_device_resume(CMIOHardwarePlugInRef self, CMIODeviceID device) {
    (void)self; (void)device;
    return kCMIOHardwareNoError;
}

static OSStatus cam_device_start_stream(CMIOHardwarePlugInRef self, CMIODeviceID device, CMIOStreamID stream) {
    VmiaCameraPlugIn *c = (VmiaCameraPlugIn *)self;
    if (!c || device != c->device_id || stream != c->stream_id) return kCMIOHardwareBadObjectError;
    pthread_mutex_lock(&c->lock);
    if (!c->streaming) {
        c->streaming = 1;
        if (!c->timer_queue) c->timer_queue = dispatch_queue_create("com.vmia.camera.frames", DISPATCH_QUEUE_SERIAL);
        c->timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, c->timer_queue);
        if (c->timer) {
            uint64_t interval_ns = 1000000000ULL / kCamFps;
            dispatch_source_set_timer(c->timer, dispatch_time(DISPATCH_TIME_NOW, 0), interval_ns, interval_ns / 4);
            dispatch_source_set_event_handler(c->timer, ^{ emit_frame(c); });
            dispatch_resume(c->timer);
        }
    }
    pthread_mutex_unlock(&c->lock);
    return kCMIOHardwareNoError;
}

static OSStatus cam_device_stop_stream(CMIOHardwarePlugInRef self, CMIODeviceID device, CMIOStreamID stream) {
    VmiaCameraPlugIn *c = (VmiaCameraPlugIn *)self;
    if (!c || device != c->device_id || stream != c->stream_id) return kCMIOHardwareBadObjectError;
    pthread_mutex_lock(&c->lock);
    stop_timer_locked(c);
    pthread_mutex_unlock(&c->lock);
    return kCMIOHardwareNoError;
}

static OSStatus cam_device_process_avc(CMIOHardwarePlugInRef self, CMIODeviceID device, CMIODeviceAVCCommand *ioAVCCommand) {
    (void)self; (void)device; (void)ioAVCCommand;
    return kCMIOHardwareUnsupportedOperationError;
}

static OSStatus cam_device_process_rs422(CMIOHardwarePlugInRef self, CMIODeviceID device, CMIODeviceRS422Command *ioRS422Command) {
    (void)self; (void)device; (void)ioRS422Command;
    return kCMIOHardwareUnsupportedOperationError;
}

static OSStatus cam_stream_copy_buffer_queue(CMIOHardwarePlugInRef self, CMIOStreamID stream,
                                             CMIODeviceStreamQueueAlteredProc queueAlteredProc,
                                             void *queueAlteredRefCon, CMSimpleQueueRef *queue) {
    VmiaCameraPlugIn *c = (VmiaCameraPlugIn *)self;
    if (!c || stream != c->stream_id || !queue) return kCMIOHardwareBadObjectError;
    pthread_mutex_lock(&c->lock);
    if (!c->queue) {
        OSStatus err = CMSimpleQueueCreate(kCFAllocatorDefault, kCamQueueCapacity, &c->queue);
        if (err != noErr || !c->queue) {
            pthread_mutex_unlock(&c->lock);
            return kCMIOHardwareUnspecifiedError;
        }
    }
    c->queue_altered_cb = queueAlteredProc;
    c->queue_altered_refcon = queueAlteredRefCon;
    *queue = (CMSimpleQueueRef)CFRetain(c->queue);
    pthread_mutex_unlock(&c->lock);
    return kCMIOHardwareNoError;
}

static OSStatus cam_stream_deck_play(CMIOHardwarePlugInRef self, CMIOStreamID stream) {
    (void)self; (void)stream;
    return kCMIOHardwareUnsupportedOperationError;
}
static OSStatus cam_stream_deck_stop(CMIOHardwarePlugInRef self, CMIOStreamID stream) {
    (void)self; (void)stream;
    return kCMIOHardwareUnsupportedOperationError;
}
static OSStatus cam_stream_deck_jog(CMIOHardwarePlugInRef self, CMIOStreamID stream, SInt32 speed) {
    (void)self; (void)stream; (void)speed;
    return kCMIOHardwareUnsupportedOperationError;
}
static OSStatus cam_stream_deck_cue_to(CMIOHardwarePlugInRef self, CMIOStreamID stream, Float64 frameNumber, Boolean playOnCue) {
    (void)self; (void)stream; (void)frameNumber; (void)playOnCue;
    return kCMIOHardwareUnsupportedOperationError;
}

// ============================================================================
// Interface Table & CFPlugIn Factory
// ============================================================================

static CMIOHardwarePlugInInterface g_cam_interface = {
    ._reserved = NULL,
    .QueryInterface = cam_query_interface,
    .AddRef = cam_add_ref,
    .Release = cam_release,
    .Initialize = cam_initialize,
    .InitializeWithObjectID = cam_initialize_with_object_id,
    .Teardown = cam_teardown,
    .ObjectShow = cam_object_show,
    .ObjectHasProperty = cam_has_property,
    .ObjectIsPropertySettable = cam_is_property_settable,
    .ObjectGetPropertyDataSize = cam_get_property_data_size,
    .ObjectGetPropertyData = cam_get_property_data,
    .ObjectSetPropertyData = cam_set_property_data,
    .DeviceSuspend = cam_device_suspend,
    .DeviceResume = cam_device_resume,
    .DeviceStartStream = cam_device_start_stream,
    .DeviceStopStream = cam_device_stop_stream,
    .DeviceProcessAVCCommand = cam_device_process_avc,
    .DeviceProcessRS422Command = cam_device_process_rs422,
    .StreamCopyBufferQueue = cam_stream_copy_buffer_queue,
    .StreamDeckPlay = cam_stream_deck_play,
    .StreamDeckStop = cam_stream_deck_stop,
    .StreamDeckJog = cam_stream_deck_jog,
    .StreamDeckCueTo = cam_stream_deck_cue_to,
};

static pthread_once_t g_cam_once = PTHREAD_ONCE_INIT;

static void init_cam_once(void) {
    memset(&g_cam, 0, sizeof(g_cam));
    g_cam.vtbl = &g_cam_interface;
    g_cam.ref_count = 1;
    pthread_mutex_init(&g_cam.lock, NULL);
}

__attribute__((visibility("default")))
void *VMIACamera_Create(CFAllocatorRef allocator, CFUUIDRef requestedTypeUUID) {
    (void)allocator;
    if (!requestedTypeUUID || !CFEqual(requestedTypeUUID, kCMIOHardwarePlugInTypeID))
        return NULL;
    pthread_once(&g_cam_once, init_cam_once);
    return &g_cam;
}

#pragma clang diagnostic pop
