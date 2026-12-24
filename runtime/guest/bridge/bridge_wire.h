#ifndef ELF_RUNTIME_GUEST_BRIDGE_BRIDGE_WIRE_H
#define ELF_RUNTIME_GUEST_BRIDGE_BRIDGE_WIRE_H

// What the two halves of the native bridge say to each other (refactor/60-native-bridge.md): the
// x86-64 library (bridge.h) and the AArch64 host program (arm_host.c). They share one address
// space, so pointers are pointers; AArch64 code speaks by `hvc #n`, which ends the bridge's
// VMIA_ISA_RUN (core/fs/isa_abi.h).

#include <stdint.h>

// The numbers of hvc.
#define BRIDGE_HVC_RETURN 0     // a function the bridge called has returned: its x30 points at this
#define BRIDGE_HVC_READY 1      // the host program's main has run: x0 is its struct bridge_host
#define BRIDGE_HVC_ENV 0x100    // + N: function N of JNIEnv (gen/jni_index.h)
#define BRIDGE_HVC_VM 0x200     // + N: function N of JavaVM
#define BRIDGE_HVC_LIBRARIES 0x1000 // the libraries whose functions are doors begin here

#define BRIDGE_STRING_(value) #value
#define BRIDGE_STRING(value) BRIDGE_STRING_(value)

enum { BRIDGE_HOST_VERSION = 1 };

// Addresses in AArch64 code: the host program's own, and the functions of its C library and
// dynamic linker that the bridge calls.
struct bridge_host {
    uint64_t version;
    uint64_t return_address; // hvc #BRIDGE_HVC_RETURN
    uint64_t env_stubs, vm_stubs; // function N at + 8 * N
    uint64_t dlopen, dlsym, dlclose, dlerror;
    uint64_t android_dlopen_ext, android_create_namespace, android_link_namespaces;
    uint64_t android_init_anonymous_namespace, android_get_exported_namespace;
};

#endif
