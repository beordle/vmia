#ifndef VMIA_DARWIN_IOKIT_H
#define VMIA_DARWIN_IOKIT_H

#include "abi/darwin/wire.h"

enum {
    DARWIN_IO_MAIN_PORT = 205, DARWIN_IO_OBJECT_GET_CLASS = 2800,
    DARWIN_IO_OBJECT_CONFORMS_TO = 2801, DARWIN_IO_ITERATOR_NEXT = 2802,
    DARWIN_IO_ITERATOR_RESET = 2803, DARWIN_IO_ENTRY_GET_PROPERTY = 2805,
    DARWIN_IO_ENTRY_FROM_PATH = 2809, DARWIN_IO_ENTRY_GET_NAME = 2810,
    DARWIN_IO_ENTRY_GET_CHILDREN = 2813, DARWIN_IO_ENTRY_GET_PARENTS = 2814, DARWIN_IO_SERVICE_CLOSE = 2816,
    DARWIN_IO_ENTRY_GET_PATH = 2826, DARWIN_IO_GET_ROOT_ENTRY = 2827,
    DARWIN_IO_SERVICE_GET_BUSY_STATE = 2831, DARWIN_IO_SERVICE_GET_STATE = 2856,
    DARWIN_IO_ITERATOR_IS_VALID = 2834, DARWIN_IO_ENTRY_GET_NAME_IN_PLANE = 2843,
    DARWIN_IO_ENTRY_GET_ID = 2871,
    DARWIN_IO_SERVICE_OPEN_EXTENDED = 2862, DARWIN_IO_CONNECT_METHOD = 2865,
    DARWIN_IO_SERVER_VERSION = 2877, DARWIN_IO_MATCH_SERVICE_BIN = 2880,
    DARWIN_IO_MATCH_SERVICES_BIN = 2881, DARWIN_IO_ENTRY_GET_PROPERTIES_BIN_BUF = 2888,
    DARWIN_IO_ENTRY_GET_PROPERTY_BIN_BUF = 2889,
    DARWIN_IO_RETURN_NO_MEMORY = 0xe00002bdu, DARWIN_IO_RETURN_NO_DEVICE = 0xe00002c0u,
    DARWIN_IO_RETURN_BAD_ARGUMENT = 0xe00002c2u, DARWIN_IO_RETURN_UNSUPPORTED = 0xe00002c7u,
    DARWIN_IO_RETURN_VM_ERROR = 0xe00002c8u, DARWIN_IO_RETURN_NOT_FOUND = 0xe00002f0u,
    DARWIN_IO_RETURN_NOT_PERMITTED = 0xe00002e2u,
    DARWIN_IO_NAME_MAX = 128, DARWIN_IO_PATH_MAX = 512, DARWIN_IO_INBAND_MAX = 4096,
};

typedef struct {
    char provider_class[DARWIN_IO_NAME_MAX];
    char resource[DARWIN_IO_NAME_MAX];
    char name[DARWIN_IO_NAME_MAX];
} DarwinIOMatch;

typedef struct {
    const char *key;
    const void *value;
    uint32_t type, size;
} DarwinIOProperty;

enum { DARWIN_IO_PROPERTY_STRING = 0x09000000u, DARWIN_IO_PROPERTY_DATA = 0x0a000000u };

int darwin_iokit_match(const uint8_t *bytes, size_t size, DarwinIOMatch *match);
size_t darwin_iokit_properties(uint8_t *bytes, size_t capacity, const DarwinIOProperty *properties,
                               size_t count, int dictionary);
const char *darwin_iokit_read_string(const uint8_t **bytes, size_t *size, size_t max);
const char *darwin_iokit_string(const uint8_t *bytes, size_t size, size_t max);

#endif
