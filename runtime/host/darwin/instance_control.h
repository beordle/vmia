#ifndef VMIA_DARWIN_INSTANCE_CONTROL_H
#define VMIA_DARWIN_INSTANCE_CONTROL_H

#include <stddef.h>
#include <stdint.h>

enum {
    DARWIN_INSTANCE_MAGIC = 0x31464c45,
    DARWIN_INSTANCE_DISPLAY_FRAME = 9,
    DARWIN_INSTANCE_POINTER = 10,
    DARWIN_INSTANCE_KEYBOARD = 11,
    DARWIN_INSTANCE_CLIPBOARD_SET = 12,
    DARWIN_INSTANCE_CLIPBOARD_GET = 13,
    DARWIN_INSTANCE_DISPLAY_RESIZE = 14,
    DARWIN_INSTANCE_SNAPSHOT = 15,
    DARWIN_INSTANCE_OPEN_URL_GET = 16,
    DARWIN_INSTANCE_HID_EVENT = 17,
    DARWIN_INSTANCE_CLIPBOARD_MAX = 16384,
    DARWIN_INSTANCE_OPEN_URL_MAX = 2048,
    DARWIN_SNAPSHOT_STOP = 1u,
};

typedef struct { uint32_t magic, operation, options; } DarwinInstanceRequest;

typedef struct {
    DarwinInstanceRequest request;
    uint32_t reserved;
    uint64_t previous;
} DarwinInstanceFrameRequest;

typedef struct {
    DarwinInstanceRequest request;
    uint32_t x, y, buttons;
} DarwinInstancePointerRequest;

typedef struct {
    DarwinInstanceRequest request;
    uint32_t reserved;
    uint64_t report; // 8-byte standard USB HID Boot Keyboard report
} DarwinInstanceKeyboardRequest;

typedef struct {
    DarwinInstanceRequest request;
    uint32_t kind, flags;
    int32_t x, y, z;
    uint32_t reserved;
} DarwinInstanceHidEventRequest;

// The reply includes one backing file for a new frame. EAGAIN means no change.
typedef struct {
    uint64_t serial, pixel_offset;
    uint32_t width, height, stride;
    int32_t error;
} DarwinInstanceFrame;

typedef struct {
    DarwinInstanceRequest request;
    uint32_t length;
} DarwinInstanceClipboardSetRequest;

typedef struct {
    DarwinInstanceRequest request;
    uint32_t reserved;
    uint64_t previous;
} DarwinInstanceClipboardGetRequest;

typedef struct {
    uint64_t serial;
    uint32_t length, origin;
    int32_t error;
} DarwinInstanceClipboardReply;

typedef struct {
    DarwinInstanceRequest request;
    uint32_t reserved;
    uint64_t previous;
} DarwinInstanceOpenUrlRequest;

typedef struct {
    uint64_t serial;
    uint32_t length, reserved;
    int32_t error;
} DarwinInstanceOpenUrlReply;

typedef struct {
    DarwinInstanceRequest request;
    uint32_t width, height, scale;
} DarwinInstanceResizeRequest;

typedef struct {
    uint64_t bytes;
    int32_t error;
    char message[256];
} DarwinInstanceSnapshotReply;

int darwin_instance_control_socket(const char *path, int server);
int darwin_instance_pointer(int control, uint32_t x, uint32_t y, uint32_t buttons);
int darwin_instance_keyboard(int control, uint64_t report);
int darwin_instance_hid_event(int control, uint32_t kind, uint32_t flags, int32_t x, int32_t y, int32_t z);
int darwin_instance_clipboard_set(int control, const char *utf8, size_t len);
int darwin_instance_clipboard_get(int control, uint64_t previous, uint64_t *serial, uint32_t *origin,
                                  char *buf, size_t cap, size_t *out_len);
int darwin_instance_open_url_get(int control, uint64_t previous, uint64_t *serial,
                                 char *buf, size_t cap, size_t *out_len);
int darwin_instance_display_resize(int control, uint32_t width, uint32_t height, uint32_t scale);
int darwin_instance_display_frame(int control, uint64_t previous, DarwinInstanceFrame *frame, int *file);
int darwin_instance_snapshot(const char *control, int out_fd, uint32_t options, DarwinInstanceSnapshotReply *reply);

#endif
