#ifndef VMIA_BUNDLE_PAYLOAD_H
#define VMIA_BUNDLE_PAYLOAD_H

#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#include <wchar.h>
typedef wchar_t VmPath;
#else
typedef char VmPath;
#endif

enum VmPayloadKind { VM_PAYLOAD_TAR = 1, VM_PAYLOAD_WINDOWS = 2 };
enum VmPayloadMachine { VM_MACHINE_X86_64 = 62, VM_MACHINE_AARCH64 = 183 };

typedef struct {
    const unsigned char *bytes;
    size_t size, base_size;
    unsigned kind, machine;
} VmPayload;

// 0 means no footer, 1 means a valid footer, -1 means a malformed footer.
int vmia_payload_find(const unsigned char *file, size_t size, VmPayload *payload);
int vmia_compile(int argc, VmPath **argv, const VmPath *self);

#endif
