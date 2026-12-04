#include "audio.h"
#include "../../core/instance/device_slot.h"

#import <AVFoundation/AVFoundation.h>
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

enum { AUDIO_RATE = 48000, AUDIO_FRAMES = 480, AUDIO_BUFFERS = 3 };

typedef struct {
    bool input;
    int fd;
    DeviceSlot slot;
    AudioDeviceID device;
    AudioDeviceID selected_id;
    CFStringRef selected_uid;
    AudioQueueRef queue;
    unsigned retry;
    unsigned quiet;
    _Atomic uint64_t frames;
    uint64_t previous_frames;
} AudioRoute;

struct MacAudio {
    int directory;
    int control;
    pthread_t thread;
    atomic_bool stop;
    bool requested_microphone;
    AudioRoute input;
    AudioRoute output;
};

static AudioObjectPropertyAddress property(AudioObjectPropertySelector selector, AudioObjectPropertyScope scope) {
    return (AudioObjectPropertyAddress){selector, scope, kAudioObjectPropertyElementMain};
}

static OSStatus get_property(AudioObjectID id, AudioObjectPropertyAddress address, void *value, UInt32 size) {
    return AudioObjectGetPropertyData(id, &address, 0, NULL, &size, value);
}

static AudioDeviceID default_device(bool input) {
    AudioDeviceID device = kAudioObjectUnknown;
    AudioObjectPropertySelector selector = input ? kAudioHardwarePropertyDefaultInputDevice :
                                                   kAudioHardwarePropertyDefaultOutputDevice;
    get_property(kAudioObjectSystemObject, property(selector, kAudioObjectPropertyScopeGlobal),
                 &device, sizeof(device));
    return device;
}

static CFStringRef copy_device_uid(AudioDeviceID device) {
    CFStringRef uid = NULL;
    if (get_property(device, property(kAudioDevicePropertyDeviceUID, kAudioObjectPropertyScopeGlobal),
                     &uid, sizeof(uid))) return NULL;
    return uid;
}

static unsigned device_channels(AudioDeviceID id, bool input) {
    AudioObjectPropertyAddress address = property(kAudioDevicePropertyStreamConfiguration,
        input ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput);
    UInt32 size;
    if (AudioObjectGetPropertyDataSize(id, &address, 0, NULL, &size) || !size) return 0;
    AudioBufferList *buffers = malloc(size);
    if (!buffers) return 0;
    unsigned channels = 0;
    if (!AudioObjectGetPropertyData(id, &address, 0, NULL, &size, buffers)) {
        for (UInt32 i = 0; i < buffers->mNumberBuffers; ++i)
            channels += buffers->mBuffers[i].mNumberChannels;
    }
    free(buffers);
    return channels;
}

static int list_devices(FILE *out) {
    AudioObjectPropertyAddress address = property(kAudioHardwarePropertyDevices, kAudioObjectPropertyScopeGlobal);
    UInt32 size;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &address, 0, NULL, &size)) return -1;
    fprintf(out, "DIRECTION\tID\tDEFAULT\tCHANNELS\tNAME\n");
    if (!size) return 0;
    AudioDeviceID *devices = malloc(size);
    if (!devices) return -1;
    OSStatus error = AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, 0, NULL, &size, devices);
    AudioDeviceID defaults[] = {default_device(false), default_device(true)};
    for (size_t i = 0; !error && i < size / sizeof(*devices); ++i) {
        AudioDeviceID id = devices[i];
        CFStringRef name = NULL;
        char label[512] = "(unnamed)";
        if (!get_property(id, property(kAudioObjectPropertyName, kAudioObjectPropertyScopeGlobal),
                          &name, sizeof(name)) && name) {
            if (!CFStringGetCString(name, label, sizeof(label), kCFStringEncodingUTF8))
                strcpy(label, "(unnamed)");
            CFRelease(name);
        }
        for (unsigned input = 0; input < 2; ++input) {
            unsigned channels = device_channels(id, input);
            if (channels) fprintf(out, "%s\t%u\t%s\t%u\t%s\n", input ? "input" : "output",
                                  id, id == defaults[input] ? "yes" : "-", channels, label);
        }
    }
    free(devices);
    return error ? -1 : 0;
}

static int list_host_devices(void) {
    if (!list_devices(stdout)) return 0;
    fputs("vmia: could not list Core Audio devices\n", stderr);
    return 1;
}

static int checked_open(int directory, const char *name, int flags, mode_t type) {
    int fd = openat(directory, name, flags | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return -1;
    struct stat info;
    if (!fstat(fd, &info) && (info.st_mode & S_IFMT) == type) return fd;
    close(fd);
    return -1;
}

static bool marker(int directory, const char *name) {
    struct stat info;
    return !fstatat(directory, name, &info, AT_SYMLINK_NOFOLLOW) && S_ISREG(info.st_mode);
}

static AudioDeviceID read_selection(int directory, bool input) {
    int fd = checked_open(directory, input ? "input.selected" : "output.selected", O_RDONLY, S_IFREG);
    if (fd < 0) return kAudioObjectUnknown;
    char value[16] = {0};
    ssize_t length = read(fd, value, sizeof(value) - 1);
    close(fd);
    if (length <= 0) return kAudioObjectUnknown;
    char *end;
    unsigned long id = strtoul(value, &end, 10);
    if ((*end && strcmp(end, "\n")) || !id || id > UINT32_MAX) return kAudioObjectUnknown;
    return (AudioDeviceID)id;
}

static AudioDeviceID desired_device(MacAudio *audio, AudioRoute *route) {
    AudioDeviceID selected = read_selection(audio->control, route->input);
    if (route->selected_id != selected) {
        if (route->selected_uid) CFRelease(route->selected_uid);
        route->selected_id = selected;
        route->selected_uid = selected && device_channels(selected, route->input) ? copy_device_uid(selected) : NULL;
    }
    if (marker(audio->control, route->input ? "input.detached" : "output.detached"))
        return kAudioObjectUnknown;
    if (!selected) return default_device(route->input);
    if (!route->selected_uid) return kAudioObjectUnknown;

    // Core Audio can assign a different object ID when USB hardware reappears.
    AudioDeviceID device = kAudioObjectUnknown;
    UInt32 size = sizeof(device);
    AudioObjectPropertyAddress address =
        property(kAudioHardwarePropertyTranslateUIDToDevice, kAudioObjectPropertyScopeGlobal);
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &address, sizeof(route->selected_uid),
                                   &route->selected_uid, &size, &device)) return kAudioObjectUnknown;
    return device;
}

static size_t playback_fill(AudioRoute *route, void *data, size_t size) {
    ssize_t bytes = read(route->fd, data, size);
    size_t received = bytes > 0 ? (size_t)bytes : 0;
    memset((char *)data + received, 0, size - received);
    return received;
}

static void playback_callback(void *context, AudioQueueRef queue, AudioQueueBufferRef buffer) {
    AudioRoute *route = context;
    size_t bytes = playback_fill(route, buffer->mAudioData, buffer->mAudioDataBytesCapacity);
    atomic_fetch_add_explicit(&route->frames, bytes / 4, memory_order_relaxed);
    buffer->mAudioDataByteSize = buffer->mAudioDataBytesCapacity;
    AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);
}

static void recording_callback(void *context, AudioQueueRef queue, AudioQueueBufferRef buffer,
                               const AudioTimeStamp *start, UInt32 packets, const AudioStreamPacketDescription *descriptions) {
    (void)start;
    (void)packets;
    (void)descriptions;
    AudioRoute *route = context;
    // Bounded, nonblocking FIFO. The audio callback never waits for guest code.
    ssize_t bytes = write(route->fd, buffer->mAudioData, buffer->mAudioDataByteSize);
    if (bytes > 0)
        atomic_fetch_add_explicit(&route->frames, (size_t)bytes / 2, memory_order_relaxed);
    AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);
}

static void end_queue(AudioRoute *route) {
    if (!route->queue) return;
    AudioQueueDispose(route->queue, true);
    route->queue = NULL;
}

static void start_queue(AudioRoute *route) {
    route->quiet = 0;
    AudioStreamBasicDescription format = {
        .mSampleRate = AUDIO_RATE, .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked,
        .mBytesPerPacket = route->input ? 2 : 4, .mFramesPerPacket = 1,
        .mBytesPerFrame = route->input ? 2 : 4, .mChannelsPerFrame = route->input ? 1 : 2,
        .mBitsPerChannel = 16,
    };
    CFStringRef uid = copy_device_uid(route->device);
    OSStatus error = uid ? noErr : kAudioQueueErr_InvalidDevice;
    if (!error && route->input)
        error = AudioQueueNewInput(&format, recording_callback, route, NULL, NULL, 0, &route->queue);
    else if (!error)
        error = AudioQueueNewOutput(&format, playback_callback, route, NULL, NULL, 0, &route->queue);
    if (!error)
        error = AudioQueueSetProperty(route->queue, kAudioQueueProperty_CurrentDevice, &uid, sizeof(uid));
    if (uid) CFRelease(uid);
    for (unsigned i = 0; !error && i < AUDIO_BUFFERS; ++i) {
        AudioQueueBufferRef buffer;
        error = AudioQueueAllocateBuffer(route->queue, AUDIO_FRAMES * format.mBytesPerFrame, &buffer);
        if (error) break;
        if (!route->input) {
            memset(buffer->mAudioData, 0, buffer->mAudioDataBytesCapacity);
            buffer->mAudioDataByteSize = buffer->mAudioDataBytesCapacity;
        }
        error = AudioQueueEnqueueBuffer(route->queue, buffer, 0, NULL);
    }
    if (!error) error = AudioQueueStart(route->queue, NULL);
    if (error) {
        end_queue(route);
        route->retry = 100;
        fprintf(stderr, "vmia: could not start Core Audio %s (%d)\n", route->input ? "input" : "output", error);
    }
}

static void bind_device(AudioRoute *route, AudioDeviceID device) {
    if (device == route->device) return;
    uint64_t generation = route->slot.generation;
    if (device_slot_begin_remove(&route->slot, generation)) {
        end_queue(route); // Immediate disposal retires every callback before reattachment.
        device_slot_drained(&route->slot, generation);
        device_slot_removed(&route->slot, generation);
    }
    route->device = device;
    route->retry = 0;
    if (device != kAudioObjectUnknown) device_slot_attach(&route->slot);
}

static bool microphone_allowed(MacAudio *audio) {
    AVAuthorizationStatus status = [AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio];
    if (status == AVAuthorizationStatusNotDetermined && !audio->requested_microphone) {
        audio->requested_microphone = true;
        dispatch_async(dispatch_get_main_queue(), ^{
            [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:^(__unused BOOL granted) {}];
        });
    }
    return status == AVAuthorizationStatusAuthorized;
}

static void update_route(MacAudio *audio, AudioRoute *route, bool recording, bool refresh) {
    if (route->fd < 0)
        route->fd = checked_open(audio->directory, route->input ? "input" : "output",
                                 route->input ? O_RDWR : O_RDONLY, S_IFIFO);
    if (refresh) {
        bind_device(route, desired_device(audio, route));
        if (route->queue) {
            UInt32 running = 1, size = sizeof(running);
            if (!AudioQueueGetProperty(route->queue, kAudioQueueProperty_IsRunning, &running, &size) && !running)
                end_queue(route);
        }
        if (route->queue && !route->input) {
            uint64_t frames = atomic_load_explicit(&route->frames, memory_order_relaxed);
            route->quiet = frames == route->previous_frames ? route->quiet + 1 : 0;
            route->previous_frames = frames;
            if (route->quiet == 20) end_queue(route);
        }
    }
    if (route->fd < 0) return;
    if (route->input && !recording) {
        end_queue(route);
        return;
    }
    int available = 0;
    if (!route->input) ioctl(route->fd, FIONREAD, &available);
    if (route->retry) route->retry--;
    if (!route->queue && route->slot.phase == DEVICE_SLOT_ATTACHED && !route->retry &&
        (route->input ? refresh && microphone_allowed(audio) : available > 0))
        start_queue(route);
    if (route->queue) return;

    // Keep the guest's Pulse stream clock moving during a virtual unplug and
    // while waiting for microphone permission, even with no hardware attached.
    if (route->input) {
        char silence[AUDIO_FRAMES * 2] = {0};
        write(route->fd, silence, sizeof(silence));
    } else if (available) {
        char discard[AUDIO_FRAMES * 4];
        read(route->fd, discard, sizeof(discard));
    }
}

static FILE *open_report(int directory, const char *temporary) {
    unlinkat(directory, temporary, 0);
    int fd = openat(directory, temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return NULL;
    FILE *file = fdopen(fd, "w");
    if (!file) close(fd);
    return file;
}

static int open_control(const char *socket) {
    char path[PATH_MAX];
    if (strlcpy(path, socket, sizeof(path)) >= sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    char *name = strrchr(path, '/');
    if (!name || strcmp(name + 1, "c.sock")) {
        errno = EINVAL;
        return -1;
    }
    *name = 0;
    int instance = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (instance < 0) return -1;
    struct stat info;
    int control = -1;
    if (!fstatat(instance, "c.sock", &info, AT_SYMLINK_NOFOLLOW)) {
        if (S_ISSOCK(info.st_mode) && info.st_uid == geteuid())
            control = openat(instance, MAC_AUDIO_CONTROL_DIRECTORY, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        else
            errno = EINVAL;
    }
    int error = errno;
    close(instance);
    errno = error;
    return control;
}

static int selection_write(int directory, const char *name, AudioDeviceID id) {
    char temporary[64];
    snprintf(temporary, sizeof(temporary), ".selection.%d", (int)getpid());
    FILE *file = open_report(directory, temporary);
    if (!file) return -1;
    int result = fprintf(file, "%u\n", id);
    int close_result = fclose(file);
    if (result >= 0 && !close_result && !renameat(directory, temporary, directory, name)) return 0;
    int error = errno;
    unlinkat(directory, temporary, 0);
    errno = error;
    return -1;
}

static int clear_setting(int directory, const char *name) {
    return unlinkat(directory, name, 0) && errno != ENOENT ? -1 : 0;
}

static int set_attachment(int directory, const char *name, bool attached) {
    if (attached) return clear_setting(directory, name);
    int fd = openat(directory, name, O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
    return fd < 0 ? -1 : close(fd);
}

static int show_status(int directory) {
    int fd = checked_open(directory, "status", O_RDONLY, S_IFREG);
    if (fd < 0) {
        errno = ENOENT;
        return -1;
    }
    FILE *file = fdopen(fd, "r");
    if (!file) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    char line[256];
    while (fgets(line, sizeof(line), file))
        if (fputs(line, stdout) == EOF) break;
    int result = ferror(file) || ferror(stdout) ? -1 : 0;
    fclose(file);
    return result;
}

int mac_audio_command(int argc, char *const argv[]) {
    if (argc == 1 && !strcmp(argv[0], "devices")) return list_host_devices();
    if (argc >= 3 && !strcmp(argv[0], "--instance")) {
        const char *operation = argv[2];
        bool status = argc == 3 && !strcmp(operation, "status");
        bool attach = argc == 4 && !strcmp(operation, "attach");
        bool detach = argc == 4 && !strcmp(operation, "detach");
        bool select = argc == 5 && !strcmp(operation, "select");
        bool all = argc >= 4 && !strcmp(argv[3], "all");
        bool input = argc >= 4 && !strcmp(argv[3], "input");
        bool output = argc >= 4 && !strcmp(argv[3], "output");
        if (status || ((attach || detach) && (input || output || all)) || (select && (input || output))) {
            int control = open_control(argv[1]);
            if (control < 0) {
                fprintf(stderr, "vmia audio: cannot open instance audio controls: %s\n", strerror(errno));
                return 1;
            }
            int result = 0;
            if (status) {
                result = show_status(control);
            } else if (attach || detach) {
                if (input || all) result = set_attachment(control, "input.detached", attach);
                if (!result && (output || all)) result = set_attachment(control, "output.detached", attach);
            } else {
                const char *name = input ? "input.selected" : "output.selected";
                if (!strcmp(argv[4], "default")) {
                    result = clear_setting(control, name);
                } else {
                    char *end;
                    unsigned long id = strtoul(argv[4], &end, 10);
                    if (!id || id > UINT32_MAX || *end || !device_channels((AudioDeviceID)id, input)) {
                        errno = EINVAL;
                        result = -1;
                    } else {
                        result = selection_write(control, name, (AudioDeviceID)id);
                    }
                }
            }
            if (result) fprintf(stderr, "vmia audio: %s: %s\n", operation, strerror(errno));
            close(control);
            return result != 0;
        }
    }
    fputs("Usage: vmia audio devices | vmia audio --instance SOCKET "
          "{status|{attach|detach} {input|output|all}|select {input|output} {default|ID}}\n", stderr);
    return 2;
}

static void report_status(FILE *report, const AudioRoute *route) {
    uint64_t frames = atomic_load_explicit(&route->frames, memory_order_relaxed);
    fprintf(report, "%s\t%s\t%u\t%llu\t%s\t%llu\n", route->input ? "input" : "output",
            route->device ? "attached" : "detached", route->device, (unsigned long long)route->slot.generation,
            route->queue ? "active" : "idle", (unsigned long long)frames);
}

static void *audio_thread(void *context) {
    MacAudio *audio = context;
    unsigned cycle = 0;
    while (!atomic_load_explicit(&audio->stop, memory_order_relaxed)) {
        @autoreleasepool {
            bool recording = marker(audio->directory, "recording");
            update_route(audio, &audio->input, recording, cycle % 10 == 0);
            update_route(audio, &audio->output, false, cycle % 10 == 0);
            if (cycle % 10 == 0) {
                FILE *report = open_report(audio->control, "status.new");
                if (report) {
                    fprintf(report, "DIRECTION\tSTATE\tID\tGENERATION\tHARDWARE\tFRAMES\n");
                    report_status(report, &audio->input);
                    report_status(report, &audio->output);
                    if (!fclose(report)) renameat(audio->control, "status.new", audio->control, "status");
                }
            }
        }
        ++cycle;
        usleep(10000);
    }
    end_queue(&audio->input);
    end_queue(&audio->output);
    if (audio->input.fd >= 0) close(audio->input.fd);
    if (audio->output.fd >= 0) close(audio->output.fd);
    if (audio->input.selected_uid) CFRelease(audio->input.selected_uid);
    if (audio->output.selected_uid) CFRelease(audio->output.selected_uid);
    return NULL;
}

MacAudio *mac_audio_start(const char *directory, const char *control_directory) {
    MacAudio *audio = calloc(1, sizeof(*audio));
    if (!audio) return NULL;
    audio->directory = open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    audio->control = open(control_directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    audio->input.fd = audio->output.fd = -1;
    audio->input.input = true;
    atomic_init(&audio->stop, false);
    atomic_init(&audio->input.frames, 0);
    atomic_init(&audio->output.frames, 0);
    if (audio->directory >= 0 && audio->control >= 0 && !pthread_create(&audio->thread, NULL, audio_thread, audio))
        return audio;
    if (audio->directory >= 0) close(audio->directory);
    if (audio->control >= 0) close(audio->control);
    free(audio);
    return NULL;
}

void mac_audio_stop(MacAudio *audio) {
    if (!audio) return;
    atomic_store_explicit(&audio->stop, true, memory_order_relaxed);
    pthread_join(audio->thread, NULL);
    close(audio->directory);
    close(audio->control);
    free(audio);
}
