// VMIAAudio: macOS CoreAudio HAL AudioServerPlugIn virtual full-duplex audio device.
//
// Exposes a virtual stereo input + output audio device ("VMIA Virtual Audio") to coreaudiod,
// with independent master volume & mute controls for both directions, a monotonic
// mach_absolute_time() hardware clock, and real-time PCM I/O bridged to /dev/dsp (HostAudio).
//
// Built as VMIAAudio.driver (installed at /Library/Audio/Plug-Ins/HAL/VMIAAudio.driver).

#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

// ============================================================================
// Object IDs & Constants
// ============================================================================

enum {
    kObjectID_PlugIn = kAudioObjectPlugInObject, // 1
    kObjectID_Device = 2,
    kObjectID_Stream_Input = 3,
    kObjectID_Volume_Input_Master = 4,
    kObjectID_Mute_Input_Master = 5,
    kObjectID_Stream_Output = 6,
    kObjectID_Volume_Output_Master = 7,
    kObjectID_Mute_Output_Master = 8,
};

enum {
    kNumChannels = 2,
    kRingBufferFrameSize = 4096,
    kSampleRateDefault = 48000,
    kVolumeMinRaw = 0,
    kVolumeMaxRaw = 96,
    kLoopbackCapacityFrames = 16384,

    // Standard Linux OSS ioctl numbers supported by core/audio/dsp.c (/dev/dsp).
    OSS_SNDCTL_DSP_SPEED = 0xC0045002u,
    OSS_SNDCTL_DSP_SETFMT = 0xC0045005u,
    OSS_SNDCTL_DSP_CHANNELS = 0xC0045006u,
    OSS_AFMT_S16_LE = 0x00000010u,
};

#define kVolumeMinDB (-96.0f)
#define kVolumeMaxDB (0.0f)

static const Float64 kSupportedSampleRates[] = {44100.0, 48000.0};

// ============================================================================
// Driver State
// ============================================================================

typedef struct {
    const AudioServerPlugInDriverInterface *vtbl;
    UInt32 ref_count;
    const AudioServerPlugInHostInterface *host;

    pthread_mutex_t lock;
    Float64 sample_rate;
    UInt32 io_running;
    UInt64 clock_anchor_host_time;
    Float64 host_ticks_per_frame;
    UInt64 clock_seed;

    // Master volume (0..96 raw steps -> -96..0 dB) and mute (0/1) for Input & Output.
    SInt32 input_volume_raw;
    UInt32 input_mute;
    SInt32 output_volume_raw;
    UInt32 output_mute;

    // Bridge fd to VMIA's /dev/dsp full-duplex audio device (-1 if unavailable).
    int dsp_fd;

    // Fallback internal loopback ring buffer (used when /dev/dsp is unavailable).
    int16_t loopback_ring[kLoopbackCapacityFrames * kNumChannels];
    UInt32 loopback_read;
    UInt32 loopback_write;
    UInt32 loopback_frames;
} VmiaAudioDriver;

static VmiaAudioDriver g_driver;

// ============================================================================
// Helpers: Volume, Format, Clock, /dev/dsp Bridge
// ============================================================================

static Float32 raw_to_scalar(SInt32 raw) {
    if (raw <= kVolumeMinRaw) return 0.0f;
    if (raw >= kVolumeMaxRaw) return 1.0f;
    return (Float32)(raw - kVolumeMinRaw) / (Float32)(kVolumeMaxRaw - kVolumeMinRaw);
}

static SInt32 scalar_to_raw(Float32 scalar) {
    if (scalar <= 0.0f) return kVolumeMinRaw;
    if (scalar >= 1.0f) return kVolumeMaxRaw;
    return kVolumeMinRaw + (SInt32)lroundf(scalar * (Float32)(kVolumeMaxRaw - kVolumeMinRaw));
}

static Float32 raw_to_db(SInt32 raw) {
    return kVolumeMinDB + raw_to_scalar(raw) * (kVolumeMaxDB - kVolumeMinDB);
}

static SInt32 db_to_raw(Float32 db) {
    if (db <= kVolumeMinDB) return kVolumeMinRaw;
    if (db >= kVolumeMaxDB) return kVolumeMaxRaw;
    return scalar_to_raw((db - kVolumeMinDB) / (kVolumeMaxDB - kVolumeMinDB));
}

static Float32 volume_linear_gain(SInt32 raw, UInt32 muted) {
    if (muted || raw <= kVolumeMinRaw) return 0.0f;
    if (raw >= kVolumeMaxRaw) return 1.0f;
    return powf(10.0f, raw_to_db(raw) / 20.0f);
}

static AudioStreamBasicDescription make_stream_asbd(Float64 sample_rate) {
    return (AudioStreamBasicDescription){
        .mSampleRate = sample_rate,
        .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked,
        .mBytesPerPacket = sizeof(Float32) * kNumChannels,
        .mFramesPerPacket = 1,
        .mBytesPerFrame = sizeof(Float32) * kNumChannels,
        .mChannelsPerFrame = kNumChannels,
        .mBitsPerChannel = 32,
        .mReserved = 0,
    };
}

static void update_clock_ticks_locked(VmiaAudioDriver *d) {
    mach_timebase_info_data_t tb = {1, 1};
    mach_timebase_info(&tb);
    Float64 ticks_per_sec = 1000000000.0 * ((Float64)tb.denom / (Float64)tb.numer);
    d->host_ticks_per_frame = ticks_per_sec / d->sample_rate;
}

static void open_dsp_locked(VmiaAudioDriver *d) {
    if (d->dsp_fd >= 0) return;
    int fd = open("/dev/dsp", O_RDWR | O_CLOEXEC);
    if (fd < 0) return;
    int fmt = (int)OSS_AFMT_S16_LE;
    int ch = kNumChannels;
    int rate = (int)d->sample_rate;
    (void)ioctl(fd, OSS_SNDCTL_DSP_SETFMT, &fmt);
    (void)ioctl(fd, OSS_SNDCTL_DSP_CHANNELS, &ch);
    (void)ioctl(fd, OSS_SNDCTL_DSP_SPEED, &rate);
    d->dsp_fd = fd;
}

static void close_dsp_locked(VmiaAudioDriver *d) {
    if (d->dsp_fd >= 0) {
        close(d->dsp_fd);
        d->dsp_fd = -1;
    }
}

// ============================================================================
// COM IUnknown
// ============================================================================

static HRESULT vmia_query_interface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
    if (!inDriver || !outInterface) return kAudioHardwareIllegalOperationError;
    CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    if (!requested) return E_NOINTERFACE;
    int match = CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(requested);
    if (!match) {
        *outInterface = NULL;
        return E_NOINTERFACE;
    }
    VmiaAudioDriver *d = (VmiaAudioDriver *)inDriver;
    __sync_fetch_and_add(&d->ref_count, 1);
    *outInterface = d;
    return S_OK;
}

static ULONG vmia_add_ref(void *inDriver) {
    VmiaAudioDriver *d = (VmiaAudioDriver *)inDriver;
    return d ? __sync_add_and_fetch(&d->ref_count, 1) : 0;
}

static ULONG vmia_release(void *inDriver) {
    VmiaAudioDriver *d = (VmiaAudioDriver *)inDriver;
    if (!d) return 0;
    UInt32 prev = __sync_fetch_and_sub(&d->ref_count, 1);
    return prev > 0 ? prev - 1 : 0;
}

// ============================================================================
// Lifecycle & Configuration
// ============================================================================

static OSStatus vmia_initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    VmiaAudioDriver *d = (VmiaAudioDriver *)inDriver;
    if (!d) return kAudioHardwareIllegalOperationError;
    pthread_mutex_lock(&d->lock);
    d->host = inHost;
    update_clock_ticks_locked(d);
    pthread_mutex_unlock(&d->lock);
    return kAudioHardwareNoError;
}

static OSStatus vmia_create_device(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription,
                                   const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID) {
    (void)inDriver; (void)inDescription; (void)inClientInfo; (void)outDeviceObjectID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus vmia_destroy_device(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID) {
    (void)inDriver; (void)inDeviceObjectID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus vmia_add_device_client(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                       const AudioServerPlugInClientInfo *inClientInfo) {
    (void)inDriver; (void)inClientInfo;
    return inDeviceObjectID == kObjectID_Device ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

static OSStatus vmia_remove_device_client(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                          const AudioServerPlugInClientInfo *inClientInfo) {
    (void)inDriver; (void)inClientInfo;
    return inDeviceObjectID == kObjectID_Device ? kAudioHardwareNoError : kAudioHardwareBadObjectError;
}

static OSStatus vmia_perform_config_change(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                           UInt64 inChangeAction, void *inChangeInfo) {
    (void)inChangeInfo;
    VmiaAudioDriver *d = (VmiaAudioDriver *)inDriver;
    if (!d || inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&d->lock);
    if (inChangeAction == 44100 || inChangeAction == 48000) {
        d->sample_rate = (Float64)inChangeAction;
        update_clock_ticks_locked(d);
        ++d->clock_seed;
        if (d->dsp_fd >= 0) {
            close_dsp_locked(d);
            open_dsp_locked(d);
        }
    }
    pthread_mutex_unlock(&d->lock);
    return kAudioHardwareNoError;
}

static OSStatus vmia_abort_config_change(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                         UInt64 inChangeAction, void *inChangeInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inChangeAction; (void)inChangeInfo;
    return kAudioHardwareNoError;
}

// ============================================================================
// Property Dispatch Helpers
// ============================================================================

static Boolean is_input_scope(AudioObjectPropertyScope s) {
    return s == kAudioObjectPropertyScopeGlobal || s == kAudioObjectPropertyScopeInput;
}

static Boolean is_output_scope(AudioObjectPropertyScope s) {
    return s == kAudioObjectPropertyScopeGlobal || s == kAudioObjectPropertyScopeOutput;
}

static Boolean vmia_has_property(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID,
                                 const AudioObjectPropertyAddress *inAddress) {
    (void)inDriver; (void)inClientProcessID;
    if (!inAddress) return false;
    AudioObjectPropertySelector sel = inAddress->mSelector;
    AudioObjectPropertyScope scope = inAddress->mScope;

    if (inObjectID == kObjectID_PlugIn) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
        case kAudioPlugInPropertyTranslateUIDToDevice:
        case kAudioPlugInPropertyResourceBundle:
            return true;
        default:
            return false;
        }
    }

    if (inObjectID == kObjectID_Device) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioObjectPropertyControlList:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyRelatedDevices:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyStreams:
        case kAudioDevicePropertyNominalSampleRate:
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyPreferredChannelsForStereo:
        case kAudioDevicePropertyPreferredChannelLayout:
            return is_input_scope(scope) || is_output_scope(scope);
        default:
            return false;
        }
    }

    if (inObjectID == kObjectID_Stream_Input || inObjectID == kObjectID_Stream_Output) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            return true;
        default:
            return false;
        }
    }

    if (inObjectID == kObjectID_Volume_Input_Master || inObjectID == kObjectID_Volume_Output_Master) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioLevelControlPropertyDecibelRange:
        case kAudioLevelControlPropertyConvertScalarToDecibels:
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            return true;
        default:
            return false;
        }
    }

    if (inObjectID == kObjectID_Mute_Input_Master || inObjectID == kObjectID_Mute_Output_Master) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioBooleanControlPropertyValue:
            return true;
        default:
            return false;
        }
    }
    return false;
}

static OSStatus vmia_is_property_settable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                          pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                          Boolean *outIsSettable) {
    (void)inDriver; (void)inClientProcessID;
    if (!inAddress || !outIsSettable) return kAudioHardwareIllegalOperationError;
    *outIsSettable = false;
    AudioObjectPropertySelector sel = inAddress->mSelector;

    if (inObjectID == kObjectID_Device && sel == kAudioDevicePropertyNominalSampleRate) {
        *outIsSettable = true;
    } else if ((inObjectID == kObjectID_Volume_Input_Master || inObjectID == kObjectID_Volume_Output_Master) &&
               (sel == kAudioLevelControlPropertyScalarValue || sel == kAudioLevelControlPropertyDecibelValue)) {
        *outIsSettable = true;
    } else if ((inObjectID == kObjectID_Mute_Input_Master || inObjectID == kObjectID_Mute_Output_Master) &&
               sel == kAudioBooleanControlPropertyValue) {
        *outIsSettable = true;
    }
    return kAudioHardwareNoError;
}

static OSStatus vmia_get_property_data_size(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                            pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                            UInt32 inQualifierDataSize, const void *inQualifierData,
                                            UInt32 *outDataSize) {
    (void)inDriver; (void)inClientProcessID; (void)inQualifierDataSize; (void)inQualifierData;
    if (!inAddress || !outDataSize) return kAudioHardwareIllegalOperationError;
    AudioObjectPropertySelector sel = inAddress->mSelector;
    AudioObjectPropertyScope scope = inAddress->mScope;

    if (inObjectID == kObjectID_PlugIn) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioPlugInPropertyTranslateUIDToDevice:
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
        case kAudioPlugInPropertyResourceBundle:
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Device) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod:
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyRelatedDevices:
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyStreams:
            if (scope == kAudioObjectPropertyScopeInput || scope == kAudioObjectPropertyScopeOutput)
                *outDataSize = sizeof(AudioObjectID);
            else
                *outDataSize = 2 * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyControlList:
            *outDataSize = 4 * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
            if (scope == kAudioObjectPropertyScopeInput || scope == kAudioObjectPropertyScopeOutput)
                *outDataSize = 3 * sizeof(AudioObjectID);
            else
                *outDataSize = 6 * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyNominalSampleRate:
            *outDataSize = sizeof(Float64);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates:
            *outDataSize = (UInt32)(sizeof(kSupportedSampleRates) / sizeof(Float64)) * sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelsForStereo:
            *outDataSize = 2 * sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelLayout:
            *outDataSize = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
                                    kNumChannels * sizeof(AudioChannelDescription));
            return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Stream_Input || inObjectID == kObjectID_Stream_Output) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            *outDataSize = sizeof(AudioStreamBasicDescription);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            *outDataSize = (UInt32)(sizeof(kSupportedSampleRates) / sizeof(Float64)) * sizeof(AudioStreamRangedDescription);
            return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Volume_Input_Master || inObjectID == kObjectID_Volume_Output_Master) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioLevelControlPropertyConvertScalarToDecibels:
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            *outDataSize = sizeof(Float32);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelRange:
            *outDataSize = sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Mute_Input_Master || inObjectID == kObjectID_Mute_Output_Master) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioBooleanControlPropertyValue:
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }
    return kAudioHardwareBadObjectError;
}

static OSStatus vmia_get_property_data(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                       pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                       UInt32 inQualifierDataSize, const void *inQualifierData,
                                       UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)inClientProcessID;
    VmiaAudioDriver *d = (VmiaAudioDriver *)inDriver;
    if (!d || !inAddress || !outDataSize || !outData) return kAudioHardwareIllegalOperationError;
    AudioObjectPropertySelector sel = inAddress->mSelector;
    AudioObjectPropertyScope scope = inAddress->mScope;

    if (inObjectID == kObjectID_PlugIn) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
            if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID *)outData = kAudioObjectClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            if (inDataSize < sizeof(AudioClassID)) return kAudioHardwareBadPropertySizeError;
            *(AudioClassID *)outData = kAudioPlugInClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID *)outData = kAudioObjectUnknown;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
            if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef *)outData = CFSTR("VMIA");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioPlugInPropertyResourceBundle:
            if (inDataSize < sizeof(CFStringRef)) return kAudioHardwareBadPropertySizeError;
            *(CFStringRef *)outData = CFSTR("");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
            if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            *(AudioObjectID *)outData = kObjectID_Device;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            if (inDataSize < sizeof(AudioObjectID)) return kAudioHardwareBadPropertySizeError;
            AudioObjectID dev = kAudioObjectUnknown;
            if (inQualifierDataSize >= sizeof(CFStringRef) && inQualifierData) {
                CFStringRef uid = *(const CFStringRef *)inQualifierData;
                if (uid && CFEqual(uid, CFSTR("VMIAAudioDevice"))) dev = kObjectID_Device;
            }
            *(AudioObjectID *)outData = dev;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        }
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Device) {
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioObjectClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioDeviceClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjectID_PlugIn;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyName:
            *(CFStringRef *)outData = CFSTR("VMIA Virtual Audio");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyManufacturer:
            *(CFStringRef *)outData = CFSTR("VMIA");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceUID:
            *(CFStringRef *)outData = CFSTR("VMIAAudioDevice");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyModelUID:
            *(CFStringRef *)outData = CFSTR("VMIAAudioModel");
            *outDataSize = sizeof(CFStringRef);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyTransportType:
            *(UInt32 *)outData = kAudioDeviceTransportTypeVirtual;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyRelatedDevices:
            *(AudioObjectID *)outData = kObjectID_Device;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyClockDomain:
            *(UInt32 *)outData = 0;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceIsAlive:
            *(UInt32 *)outData = 1;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceIsRunning:
            pthread_mutex_lock(&d->lock);
            *(UInt32 *)outData = d->io_running ? 1u : 0u;
            pthread_mutex_unlock(&d->lock);
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            *(UInt32 *)outData = 1;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyLatency:
            *(UInt32 *)outData = 0;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertySafetyOffset:
            *(UInt32 *)outData = 64;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyIsHidden:
            *(UInt32 *)outData = 0;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyZeroTimeStampPeriod:
            *(UInt32 *)outData = kRingBufferFrameSize;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyStreams: {
            AudioObjectID *ids = (AudioObjectID *)outData;
            UInt32 max_n = inDataSize / sizeof(AudioObjectID);
            UInt32 n = 0;
            if (is_input_scope(scope) && n < max_n) ids[n++] = kObjectID_Stream_Input;
            if (is_output_scope(scope) && n < max_n) ids[n++] = kObjectID_Stream_Output;
            *outDataSize = n * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        }
        case kAudioObjectPropertyControlList: {
            static const AudioObjectID ctrls[4] = {
                kObjectID_Volume_Input_Master, kObjectID_Mute_Input_Master,
                kObjectID_Volume_Output_Master, kObjectID_Mute_Output_Master,
            };
            UInt32 n = inDataSize / sizeof(AudioObjectID);
            if (n > 4) n = 4;
            memcpy(outData, ctrls, n * sizeof(AudioObjectID));
            *outDataSize = n * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        }
        case kAudioObjectPropertyOwnedObjects: {
            AudioObjectID *ids = (AudioObjectID *)outData;
            UInt32 max_n = inDataSize / sizeof(AudioObjectID);
            UInt32 n = 0;
            if (is_input_scope(scope)) {
                if (n < max_n) ids[n++] = kObjectID_Stream_Input;
                if (n < max_n) ids[n++] = kObjectID_Volume_Input_Master;
                if (n < max_n) ids[n++] = kObjectID_Mute_Input_Master;
            }
            if (is_output_scope(scope)) {
                if (n < max_n) ids[n++] = kObjectID_Stream_Output;
                if (n < max_n) ids[n++] = kObjectID_Volume_Output_Master;
                if (n < max_n) ids[n++] = kObjectID_Mute_Output_Master;
            }
            *outDataSize = n * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyNominalSampleRate:
            pthread_mutex_lock(&d->lock);
            *(Float64 *)outData = d->sample_rate;
            pthread_mutex_unlock(&d->lock);
            *outDataSize = sizeof(Float64);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            UInt32 count = (UInt32)(sizeof(kSupportedSampleRates) / sizeof(Float64));
            UInt32 max_n = inDataSize / sizeof(AudioValueRange);
            if (count > max_n) count = max_n;
            AudioValueRange *ranges = (AudioValueRange *)outData;
            for (UInt32 i = 0; i < count; ++i) {
                ranges[i].mMinimum = kSupportedSampleRates[i];
                ranges[i].mMaximum = kSupportedSampleRates[i];
            }
            *outDataSize = count * sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        }
        case kAudioDevicePropertyPreferredChannelsForStereo:
            if (inDataSize < 2 * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            ((UInt32 *)outData)[0] = 1;
            ((UInt32 *)outData)[1] = 2;
            *outDataSize = 2 * sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioDevicePropertyPreferredChannelLayout: {
            UInt32 needed = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
                                     kNumChannels * sizeof(AudioChannelDescription));
            if (inDataSize < needed) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *layout = (AudioChannelLayout *)outData;
            memset(layout, 0, needed);
            layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            layout->mNumberChannelDescriptions = kNumChannels;
            layout->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
            layout->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            *outDataSize = needed;
            return kAudioHardwareNoError;
        }
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Stream_Input || inObjectID == kObjectID_Stream_Output) {
        int is_in = (inObjectID == kObjectID_Stream_Input);
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioObjectClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioStreamClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjectID_Device;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyIsActive:
            *(UInt32 *)outData = 1;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyDirection:
            *(UInt32 *)outData = is_in ? 1u : 0u; // 1 = input, 0 = output
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyTerminalType:
            *(UInt32 *)outData = is_in ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyStartingChannel:
            *(UInt32 *)outData = 1;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyLatency:
            *(UInt32 *)outData = 0;
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
            if (inDataSize < sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
            pthread_mutex_lock(&d->lock);
            *(AudioStreamBasicDescription *)outData = make_stream_asbd(d->sample_rate);
            pthread_mutex_unlock(&d->lock);
            *outDataSize = sizeof(AudioStreamBasicDescription);
            return kAudioHardwareNoError;
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            UInt32 count = (UInt32)(sizeof(kSupportedSampleRates) / sizeof(Float64));
            UInt32 max_n = inDataSize / sizeof(AudioStreamRangedDescription);
            if (count > max_n) count = max_n;
            AudioStreamRangedDescription *descs = (AudioStreamRangedDescription *)outData;
            for (UInt32 i = 0; i < count; ++i) {
                descs[i].mFormat = make_stream_asbd(kSupportedSampleRates[i]);
                descs[i].mSampleRateRange.mMinimum = kSupportedSampleRates[i];
                descs[i].mSampleRateRange.mMaximum = kSupportedSampleRates[i];
            }
            *outDataSize = count * sizeof(AudioStreamRangedDescription);
            return kAudioHardwareNoError;
        }
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Volume_Input_Master || inObjectID == kObjectID_Volume_Output_Master) {
        int is_in = (inObjectID == kObjectID_Volume_Input_Master);
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioLevelControlClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioVolumeControlClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjectID_Device;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioControlPropertyScope:
            *(AudioObjectPropertyScope *)outData = is_in ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
            *outDataSize = sizeof(AudioObjectPropertyScope);
            return kAudioHardwareNoError;
        case kAudioControlPropertyElement:
            *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain;
            *outDataSize = sizeof(AudioObjectPropertyElement);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyScalarValue:
            pthread_mutex_lock(&d->lock);
            *(Float32 *)outData = raw_to_scalar(is_in ? d->input_volume_raw : d->output_volume_raw);
            pthread_mutex_unlock(&d->lock);
            *outDataSize = sizeof(Float32);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelValue:
            pthread_mutex_lock(&d->lock);
            *(Float32 *)outData = raw_to_db(is_in ? d->input_volume_raw : d->output_volume_raw);
            pthread_mutex_unlock(&d->lock);
            *outDataSize = sizeof(Float32);
            return kAudioHardwareNoError;
        case kAudioLevelControlPropertyDecibelRange: {
            AudioValueRange r = {.mMinimum = kVolumeMinDB, .mMaximum = kVolumeMaxDB};
            *(AudioValueRange *)outData = r;
            *outDataSize = sizeof(AudioValueRange);
            return kAudioHardwareNoError;
        }
        case kAudioLevelControlPropertyConvertScalarToDecibels: {
            Float32 scalar = *(Float32 *)outData;
            *(Float32 *)outData = raw_to_db(scalar_to_raw(scalar));
            *outDataSize = sizeof(Float32);
            return kAudioHardwareNoError;
        }
        case kAudioLevelControlPropertyConvertDecibelsToScalar: {
            Float32 db = *(Float32 *)outData;
            *(Float32 *)outData = raw_to_scalar(db_to_raw(db));
            *outDataSize = sizeof(Float32);
            return kAudioHardwareNoError;
        }
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    if (inObjectID == kObjectID_Mute_Input_Master || inObjectID == kObjectID_Mute_Output_Master) {
        int is_in = (inObjectID == kObjectID_Mute_Input_Master);
        switch (sel) {
        case kAudioObjectPropertyBaseClass:
            *(AudioClassID *)outData = kAudioBooleanControlClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyClass:
            *(AudioClassID *)outData = kAudioMuteControlClassID;
            *outDataSize = sizeof(AudioClassID);
            return kAudioHardwareNoError;
        case kAudioObjectPropertyOwner:
            *(AudioObjectID *)outData = kObjectID_Device;
            *outDataSize = sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        case kAudioControlPropertyScope:
            *(AudioObjectPropertyScope *)outData = is_in ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput;
            *outDataSize = sizeof(AudioObjectPropertyScope);
            return kAudioHardwareNoError;
        case kAudioControlPropertyElement:
            *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain;
            *outDataSize = sizeof(AudioObjectPropertyElement);
            return kAudioHardwareNoError;
        case kAudioBooleanControlPropertyValue:
            pthread_mutex_lock(&d->lock);
            *(UInt32 *)outData = is_in ? d->input_mute : d->output_mute;
            pthread_mutex_unlock(&d->lock);
            *outDataSize = sizeof(UInt32);
            return kAudioHardwareNoError;
        default:
            return kAudioHardwareUnknownPropertyError;
        }
    }

    return kAudioHardwareBadObjectError;
}

static OSStatus vmia_set_property_data(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID,
                                       pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress,
                                       UInt32 inQualifierDataSize, const void *inQualifierData,
                                       UInt32 inDataSize, const void *inData) {
    (void)inClientProcessID; (void)inQualifierDataSize; (void)inQualifierData;
    VmiaAudioDriver *d = (VmiaAudioDriver *)inDriver;
    if (!d || !inAddress || !inData) return kAudioHardwareIllegalOperationError;
    AudioObjectPropertySelector sel = inAddress->mSelector;

    if (inObjectID == kObjectID_Device && sel == kAudioDevicePropertyNominalSampleRate) {
        if (inDataSize < sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        Float64 rate = *(const Float64 *)inData;
        if (rate != 44100.0 && rate != 48000.0) return kAudioDeviceUnsupportedFormatError;
        if (d->host && d->host->RequestDeviceConfigurationChange) {
            return d->host->RequestDeviceConfigurationChange(d->host, kObjectID_Device, (UInt64)rate, NULL);
        }
        return vmia_perform_config_change(inDriver, kObjectID_Device, (UInt64)rate, NULL);
    }

    if (inObjectID == kObjectID_Volume_Input_Master || inObjectID == kObjectID_Volume_Output_Master) {
        if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
        int is_in = (inObjectID == kObjectID_Volume_Input_Master);
        Float32 val = *(const Float32 *)inData;
        SInt32 raw = sel == kAudioLevelControlPropertyScalarValue ? scalar_to_raw(val) :
                     sel == kAudioLevelControlPropertyDecibelValue ? db_to_raw(val) : -1;
        if (raw < 0) return kAudioHardwareUnknownPropertyError;
        pthread_mutex_lock(&d->lock);
        if (is_in) d->input_volume_raw = raw;
        else d->output_volume_raw = raw;
        pthread_mutex_unlock(&d->lock);
        return kAudioHardwareNoError;
    }

    if (inObjectID == kObjectID_Mute_Input_Master || inObjectID == kObjectID_Mute_Output_Master) {
        if (sel != kAudioBooleanControlPropertyValue) return kAudioHardwareUnknownPropertyError;
        if (inDataSize < sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        int is_in = (inObjectID == kObjectID_Mute_Input_Master);
        UInt32 muted = (*(const UInt32 *)inData) ? 1u : 0u;
        pthread_mutex_lock(&d->lock);
        if (is_in) d->input_mute = muted;
        else d->output_mute = muted;
        pthread_mutex_unlock(&d->lock);
        return kAudioHardwareNoError;
    }

    return kAudioHardwareUnsupportedOperationError;
}

// ============================================================================
// Real-Time I/O Operations
// ============================================================================

static OSStatus vmia_start_io(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    (void)inClientID;
    VmiaAudioDriver *d = (VmiaAudioDriver *)inDriver;
    if (!d || inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&d->lock);
    if (d->io_running == 0) {
        d->clock_anchor_host_time = mach_absolute_time();
        update_clock_ticks_locked(d);
        open_dsp_locked(d);
    }
    ++d->io_running;
    pthread_mutex_unlock(&d->lock);
    return kAudioHardwareNoError;
}

static OSStatus vmia_stop_io(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    (void)inClientID;
    VmiaAudioDriver *d = (VmiaAudioDriver *)inDriver;
    if (!d || inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;
    pthread_mutex_lock(&d->lock);
    if (d->io_running > 0) {
        --d->io_running;
        if (d->io_running == 0) {
            close_dsp_locked(d);
            d->loopback_read = d->loopback_write = d->loopback_frames = 0;
        }
    }
    pthread_mutex_unlock(&d->lock);
    return kAudioHardwareNoError;
}

static OSStatus vmia_get_zero_timestamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                        UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime,
                                        UInt64 *outSeed) {
    (void)inClientID;
    VmiaAudioDriver *d = (VmiaAudioDriver *)inDriver;
    if (!d || inDeviceObjectID != kObjectID_Device || !outSampleTime || !outHostTime || !outSeed)
        return kAudioHardwareIllegalOperationError;
    UInt64 now = mach_absolute_time();
    Float64 ticks_per_ring = d->host_ticks_per_frame * (Float64)kRingBufferFrameSize;
    UInt64 elapsed = now >= d->clock_anchor_host_time ? (now - d->clock_anchor_host_time) : 0;
    UInt64 cycles = ticks_per_ring > 0.0 ? (UInt64)((Float64)elapsed / ticks_per_ring) : 0;
    *outSampleTime = (Float64)(cycles * kRingBufferFrameSize);
    *outHostTime = d->clock_anchor_host_time + (UInt64)((Float64)cycles * ticks_per_ring);
    *outSeed = d->clock_seed;
    return kAudioHardwareNoError;
}

static OSStatus vmia_will_do_io_operation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                          UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo,
                                          Boolean *outWillDoInPlace) {
    (void)inDriver; (void)inClientID;
    if (inDeviceObjectID != kObjectID_Device || !outWillDo || !outWillDoInPlace)
        return kAudioHardwareIllegalOperationError;
    Boolean supported = (inOperationID == kAudioServerPlugInIOOperationWriteMix ||
                         inOperationID == kAudioServerPlugInIOOperationReadInput);
    *outWillDo = supported;
    *outWillDoInPlace = true;
    return kAudioHardwareNoError;
}

static OSStatus vmia_begin_io_operation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                        UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                        const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID; (void)inOperationID;
    (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    return kAudioHardwareNoError;
}

static int16_t float_to_s16(Float32 x) {
    if (x > 1.0f) x = 1.0f;
    else if (x < -1.0f) x = -1.0f;
    return (int16_t)lroundf(x * 32767.0f);
}

static OSStatus vmia_do_io_operation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                     AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID,
                                     UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo,
                                     void *ioMainBuffer, void *ioSecondaryBuffer) {
    (void)inStreamObjectID; (void)inClientID; (void)inIOCycleInfo; (void)ioSecondaryBuffer;
    VmiaAudioDriver *d = (VmiaAudioDriver *)inDriver;
    if (!d || inDeviceObjectID != kObjectID_Device || !ioMainBuffer) return kAudioHardwareIllegalOperationError;
    if (inIOBufferFrameSize == 0) return kAudioHardwareNoError;

    UInt32 total_samples = inIOBufferFrameSize * kNumChannels;
    if (inOperationID == kAudioServerPlugInIOOperationWriteMix) {
        const Float32 *src = (const Float32 *)ioMainBuffer;
        Float32 gain = volume_linear_gain(d->output_volume_raw, d->output_mute);
        int16_t pcm[kRingBufferFrameSize * kNumChannels];
        UInt32 offset = 0;
        while (offset < total_samples) {
            UInt32 chunk = total_samples - offset;
            if (chunk > kRingBufferFrameSize * kNumChannels) chunk = kRingBufferFrameSize * kNumChannels;
            for (UInt32 i = 0; i < chunk; ++i) pcm[i] = float_to_s16(src[offset + i] * gain);
            if (d->dsp_fd >= 0) {
                (void)write(d->dsp_fd, pcm, (size_t)chunk * sizeof(int16_t));
            } else {
                // Fallback loopback ring buffer when headless / no /dev/dsp attached.
                UInt32 frames = chunk / kNumChannels;
                pthread_mutex_lock(&d->lock);
                for (UInt32 f = 0; f < frames; ++f) {
                    UInt32 w = d->loopback_write * kNumChannels;
                    d->loopback_ring[w] = pcm[f * kNumChannels];
                    d->loopback_ring[w + 1] = pcm[f * kNumChannels + 1];
                    d->loopback_write = (d->loopback_write + 1) % kLoopbackCapacityFrames;
                    if (d->loopback_frames < kLoopbackCapacityFrames) ++d->loopback_frames;
                    else d->loopback_read = (d->loopback_read + 1) % kLoopbackCapacityFrames;
                }
                pthread_mutex_unlock(&d->lock);
            }
            offset += chunk;
        }
        return kAudioHardwareNoError;
    }

    if (inOperationID == kAudioServerPlugInIOOperationReadInput) {
        Float32 *dst = (Float32 *)ioMainBuffer;
        Float32 gain = volume_linear_gain(d->input_volume_raw, d->input_mute);
        if (gain == 0.0f) {
            memset(dst, 0, (size_t)total_samples * sizeof(Float32));
            return kAudioHardwareNoError;
        }
        int16_t pcm[kRingBufferFrameSize * kNumChannels];
        UInt32 offset = 0;
        while (offset < total_samples) {
            UInt32 chunk = total_samples - offset;
            if (chunk > kRingBufferFrameSize * kNumChannels) chunk = kRingBufferFrameSize * kNumChannels;
            UInt32 got_samples = 0;
            if (d->dsp_fd >= 0) {
                ssize_t n = read(d->dsp_fd, pcm, (size_t)chunk * sizeof(int16_t));
                if (n > 0) got_samples = (UInt32)((size_t)n / sizeof(int16_t));
            } else {
                UInt32 want_frames = chunk / kNumChannels;
                pthread_mutex_lock(&d->lock);
                UInt32 take = d->loopback_frames < want_frames ? d->loopback_frames : want_frames;
                for (UInt32 f = 0; f < take; ++f) {
                    UInt32 r = d->loopback_read * kNumChannels;
                    pcm[f * kNumChannels] = d->loopback_ring[r];
                    pcm[f * kNumChannels + 1] = d->loopback_ring[r + 1];
                    d->loopback_read = (d->loopback_read + 1) % kLoopbackCapacityFrames;
                    --d->loopback_frames;
                }
                pthread_mutex_unlock(&d->lock);
                got_samples = take * kNumChannels;
            }
            for (UInt32 i = 0; i < got_samples; ++i)
                dst[offset + i] = ((Float32)pcm[i] / 32768.0f) * gain;
            if (got_samples < chunk)
                memset(dst + offset + got_samples, 0, (size_t)(chunk - got_samples) * sizeof(Float32));
            offset += chunk;
        }
        return kAudioHardwareNoError;
    }

    return kAudioHardwareNoError;
}

static OSStatus vmia_end_io_operation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID,
                                      UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize,
                                      const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID; (void)inOperationID;
    (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    return kAudioHardwareNoError;
}

// ============================================================================
// Interface Table & CFPlugIn Factory
// ============================================================================

static AudioServerPlugInDriverInterface g_driver_interface = {
    ._reserved = NULL,
    .QueryInterface = vmia_query_interface,
    .AddRef = vmia_add_ref,
    .Release = vmia_release,
    .Initialize = vmia_initialize,
    .CreateDevice = vmia_create_device,
    .DestroyDevice = vmia_destroy_device,
    .AddDeviceClient = vmia_add_device_client,
    .RemoveDeviceClient = vmia_remove_device_client,
    .PerformDeviceConfigurationChange = vmia_perform_config_change,
    .AbortDeviceConfigurationChange = vmia_abort_config_change,
    .HasProperty = vmia_has_property,
    .IsPropertySettable = vmia_is_property_settable,
    .GetPropertyDataSize = vmia_get_property_data_size,
    .GetPropertyData = vmia_get_property_data,
    .SetPropertyData = vmia_set_property_data,
    .StartIO = vmia_start_io,
    .StopIO = vmia_stop_io,
    .GetZeroTimeStamp = vmia_get_zero_timestamp,
    .WillDoIOOperation = vmia_will_do_io_operation,
    .BeginIOOperation = vmia_begin_io_operation,
    .DoIOOperation = vmia_do_io_operation,
    .EndIOOperation = vmia_end_io_operation,
};

static pthread_once_t g_init_once = PTHREAD_ONCE_INIT;

static void init_driver_once(void) {
    memset(&g_driver, 0, sizeof(g_driver));
    g_driver.vtbl = &g_driver_interface;
    g_driver.ref_count = 1;
    pthread_mutex_init(&g_driver.lock, NULL);
    g_driver.sample_rate = kSampleRateDefault;
    g_driver.clock_seed = 1;
    g_driver.input_volume_raw = kVolumeMaxRaw;
    g_driver.output_volume_raw = kVolumeMaxRaw;
    g_driver.dsp_fd = -1;
    update_clock_ticks_locked(&g_driver);
}

__attribute__((visibility("default")))
void *VMIAAudio_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
    (void)inAllocator;
    if (!inRequestedTypeUUID || !CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID))
        return NULL;
    pthread_once(&g_init_once, init_driver_once);
    return &g_driver;
}
