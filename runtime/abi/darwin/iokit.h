#ifndef VMIA_DARWIN_IOKIT_H
#define VMIA_DARWIN_IOKIT_H

#include <stddef.h>
#include <stdint.h>

enum {
    DARWIN_IO_MAIN_PORT = 205, DARWIN_IO_OBJECT_GET_CLASS = 2800,
    DARWIN_IO_OBJECT_CONFORMS_TO = 2801, DARWIN_IO_ITERATOR_NEXT = 2802,
    DARWIN_IO_ITERATOR_RESET = 2803, DARWIN_IO_ENTRY_GET_PROPERTY = 2805,
    DARWIN_IO_ENTRY_FROM_PATH = 2809, DARWIN_IO_ENTRY_GET_NAME = 2810,
    DARWIN_IO_ENTRY_GET_CHILDREN = 2813, DARWIN_IO_ENTRY_GET_PARENTS = 2814, DARWIN_IO_SERVICE_CLOSE = 2816,
    DARWIN_IO_ENTRY_SET_PROPERTIES = 2819,
    DARWIN_IO_ENTRY_GET_PATH = 2826, DARWIN_IO_GET_ROOT_ENTRY = 2827,
    DARWIN_IO_SERVICE_GET_BUSY_STATE = 2831, DARWIN_IO_ENTRY_CREATE_ITERATOR = 2833,
    DARWIN_IO_SERVICE_GET_STATE = 2856,
    DARWIN_IO_ITERATOR_IS_VALID = 2834, DARWIN_IO_ENTRY_GET_NAME_IN_PLANE = 2843,
    DARWIN_IO_ENTRY_GET_ID = 2871,
    DARWIN_IO_OBJECT_GET_SUPERCLASS = 2860, DARWIN_IO_SERVICE_OPEN_EXTENDED = 2862, DARWIN_IO_CONNECT_MAP_MEMORY_INTO_TASK = 2863,
    DARWIN_IO_CONNECT_UNMAP_MEMORY_FROM_TASK = 2864, DARWIN_IO_CONNECT_METHOD = 2865,
    DARWIN_IO_CONNECT_ASYNC_METHOD = 2866, DARWIN_IO_CONNECT_SET_NOTIFICATION_PORT = 2867,
    DARWIN_IO_ADD_INTEREST_NOTIFICATION_64 = 2869,
    DARWIN_IO_SERVER_VERSION = 2877, DARWIN_IO_MATCH_SERVICE_BIN = 2880,
    DARWIN_IO_MATCH_SERVICES_BIN = 2881, DARWIN_IO_MATCH_PROPERTY_TABLE_BIN = 2882,
    DARWIN_IO_ADD_MATCH_NOTIFICATION_BIN = 2884,
    DARWIN_IO_ENTRY_GET_PROPERTIES_BIN_BUF = 2888,
    DARWIN_IO_ENTRY_GET_PROPERTY_BIN_BUF = 2889,
    DARWIN_IO_RETURN_NO_MEMORY = 0xe00002bdu, DARWIN_IO_RETURN_NO_DEVICE = 0xe00002c0u,
    DARWIN_IO_RETURN_BAD_ARGUMENT = 0xe00002c2u, DARWIN_IO_RETURN_UNSUPPORTED = 0xe00002c7u,
    DARWIN_IO_RETURN_NOT_OPEN = 0xe00002cdu,
    DARWIN_IO_RETURN_VM_ERROR = 0xe00002c8u, DARWIN_IO_RETURN_NOT_FOUND = 0xe00002f0u,
    DARWIN_IO_RETURN_NOT_PERMITTED = 0xe00002e2u,
    DARWIN_IO_RETURN_BUSY = 0xe00002d5u, DARWIN_IO_RETURN_NO_RESOURCES = 0xe00002beu,
    DARWIN_IO_NAME_MAX = 128, DARWIN_IO_PATH_MAX = 512, DARWIN_IO_INBAND_MAX = 4096,
};

enum { DARWIN_IO_PROP_MATCH_MAX = 8 };

typedef struct {
    char key[DARWIN_IO_NAME_MAX];
    uint32_t type;
    uint64_t number;
    char string[DARWIN_IO_NAME_MAX];
} DarwinIOPropMatch;

typedef struct {
    char provider_class[DARWIN_IO_NAME_MAX];
    char resource[DARWIN_IO_NAME_MAX];
    char property_exists[DARWIN_IO_NAME_MAX];
    char name[DARWIN_IO_NAME_MAX];
    DarwinIOPropMatch props[DARWIN_IO_PROP_MATCH_MAX];
    uint32_t prop_count;
    uint64_t entry_id;
    int unmatched, present;
} DarwinIOSelector;

typedef struct {
    DarwinIOSelector service, parent;
} DarwinIOMatch;

typedef struct {
    const char *key;
    const void *value;
    uint32_t type, size;
} DarwinIOProperty;

enum { DARWIN_IO_PROPERTY_DICT = 0x01000000u, DARWIN_IO_PROPERTY_ARRAY = 0x02000000u,
       DARWIN_IO_PROPERTY_NUMBER = 0x04000000u,
       DARWIN_IO_PROPERTY_STRING = 0x09000000u, DARWIN_IO_PROPERTY_DATA = 0x0a000000u,
       DARWIN_IO_PROPERTY_BOOL = 0x0b000000u };
enum {
    DARWIN_FRAMEBUFFER_SWAP_BEGIN = 4, DARWIN_FRAMEBUFFER_SWAP_END = 5,
    DARWIN_FRAMEBUFFER_SWAP_WAIT = 6, DARWIN_FRAMEBUFFER_GET_DISPLAY_SIZE = 8,
    DARWIN_FRAMEBUFFER_COPY_DISPLAYED_SURFACE = 83,
    DARWIN_FRAMEBUFFER_WIDTH = 1280, DARWIN_FRAMEBUFFER_HEIGHT = 720,
};

enum {
    DARWIN_HID_CONNECT_MANAGER = 0x00484944,
    DARWIN_HID_CONNECT_EVENT_SERVICE = 0x65737563, // 'esuc' (kIOHIDEventServiceUserClientType)
    DARWIN_HID_OPEN = 1, DARWIN_HID_CLOSE = 2, DARWIN_HID_GET_REPORT = 12,
    DARWIN_HID_COPY_POINTER_REPORTS = 0x564d5052, // 'VMPR', VMIA Simulator client
    DARWIN_HID_POINTER_AXIS_MAX = 32767, DARWIN_HID_POINTER_BUTTONS = 7,
};

// Input is the last consumed sequence or UINT64_MAX for the current state.
// Each report packs x and y in 16 bits each, followed by buttons and scroll.
typedef struct {
    uint64_t sequence, count;
    uint64_t reports[32];
} DarwinHIDPointerBatch;

typedef struct {
    uint32_t selector, scalar_count, input_size, output_size, output_scalars;
    const uint8_t *scalars, *input;
} DarwinIOMethod;

enum {
    DARWIN_SURFACE_MAX_DIMENSION = 16384, DARWIN_SURFACE_MAX_ROW = 32768, DARWIN_SURFACE_ROW_ALIGNMENT = 128,
    DARWIN_SURFACE_CREATE = 0, DARWIN_SURFACE_LIMITS = 13, DARWIN_SURFACE_LOOKUP_PORT = 34, DARWIN_SURFACE_EXPORT_PORT = 35,
    DARWIN_SURFACE_INFO_SIZE = 3176, DARWIN_SURFACE_MAX_PLANES = 4, DARWIN_SURFACE_INFO_PLANES = 20,
};

typedef struct {
    uint32_t width, height, bytes_per_element, bytes_per_row, elements;
    uint64_t offset, size;
} DarwinSurfacePlaneLayout;

typedef struct {
    uint32_t width, height, bytes_per_element, bytes_per_row, pixel_format;
    uint64_t size;
    uint64_t address;
    uint64_t alloc_size;
    uint8_t pixel_size_casting_allowed;
    uint32_t window_id;
    uint32_t scale;
    int32_t screen_x, screen_y;
    uint32_t popup_parent_wid;
    int32_t popup_x, popup_y;
    uint32_t plane_count;
    DarwinSurfacePlaneLayout planes[DARWIN_SURFACE_MAX_PLANES];
} DarwinSurfaceLayout;

// The stock framework accepts this fixed-size result (136-byte header + 20 * 152-byte plane entries = 3176 bytes).
#pragma pack(push, 4)
typedef struct {
    uint64_t width, height, offset, base_offset, bytes_per_row, size;
    uint32_t elements;
    uint8_t reserved[100];
} DarwinSurfacePlaneInfo;

typedef struct {
    uint64_t pixels, control, state;
    uint32_t id, flags;
    uint64_t size, width, height, bytes_per_row, reserved;
    uint32_t pixel_format, format_flags;
    uint64_t mapped_size;
    uint32_t plane_count, plane_pad;
    uint32_t elements;
    uint8_t reserved_to_identity[20];
    uint64_t identity;
    uint64_t reserved_to_planes;
    DarwinSurfacePlaneInfo planes[DARWIN_SURFACE_INFO_PLANES];
} DarwinSurfaceInfo;
#pragma pack(pop)

_Static_assert(sizeof(DarwinSurfacePlaneInfo) == 152, "Darwin IOSurface plane info");
_Static_assert(sizeof(DarwinSurfaceInfo) == DARWIN_SURFACE_INFO_SIZE, "Darwin IOSurface create reply");

int darwin_iokit_match(const uint8_t *bytes, size_t size, DarwinIOMatch *match, int flat_properties);
int darwin_iokit_method(const uint8_t *bytes, size_t size, DarwinIOMethod *method);
// Only clients that implement a guest copy-out may opt into out-of-line output.
int darwin_iokit_method_output(const uint8_t *bytes, size_t size, DarwinIOMethod *method,
                               uint64_t *address, uint64_t *capacity);
uint32_t darwin_iokit_framebuffer_swap(const uint8_t *bytes, size_t size, uint32_t swap, uint32_t *surface);
uint32_t darwin_iokit_surface_layout(const uint8_t *bytes, size_t size, uint64_t page, DarwinSurfaceLayout *out);
size_t darwin_iokit_properties(uint8_t *bytes, size_t capacity, const DarwinIOProperty *properties,
                               size_t count, int dictionary);
const char *darwin_iokit_read_string(const uint8_t **bytes, size_t *size, size_t max);
const char *darwin_iokit_string(const uint8_t *bytes, size_t size, size_t max);

#endif
