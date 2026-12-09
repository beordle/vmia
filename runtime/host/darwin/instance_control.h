#ifndef VMIA_DARWIN_INSTANCE_CONTROL_H
#define VMIA_DARWIN_INSTANCE_CONTROL_H

#include <stdint.h>

enum {
    DARWIN_INSTANCE_MAGIC = 0x31464c45,
    DARWIN_INSTANCE_DISPLAY_FRAME = 9,
    DARWIN_INSTANCE_POINTER = 10,
    DARWIN_INSTANCE_KEYBOARD = 11,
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

// The reply includes one backing file for a new frame. EAGAIN means no change.
typedef struct {
    uint64_t serial, pixel_offset;
    uint32_t width, height, stride;
    int32_t error;
} DarwinInstanceFrame;

int darwin_instance_control_socket(const char *path, int server);
int darwin_instance_pointer(int control, uint32_t x, uint32_t y, uint32_t buttons);
int darwin_instance_keyboard(int control, uint64_t report);
int darwin_instance_display_frame(int control, uint64_t previous, DarwinInstanceFrame *frame, int *file);

#endif
