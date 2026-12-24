// The AArch64 half's program (bridge_wire.h; refactor/60-native-bridge.md, sections 6.1 and 6.2):
// started by the bridge inside a process whose own program is x86-64, it brings up a C library and
// a dynamic linker of its own, hands the bridge the functions it calls, and stops there. Its thread
// is the process's main thread, and the bridge's calls run on this stack, below main.

#include "bridge_wire.h"

#include <stddef.h>

// bionic's (libdl and libdl_android), whose types are the linker's own.
void *dlopen(const char *name, int flags);
void *dlsym(void *handle, const char *name);
int dlclose(void *handle);
char *dlerror(void);
void *android_dlopen_ext(const char *name, int flags, const void *info);
void *android_create_namespace(const char *, const char *, const char *, uint64_t, const char *, void *);
_Bool android_link_namespaces(void *, void *, const char *);
_Bool android_init_anonymous_namespace(const char *, const char *);
void *android_get_exported_namespace(const char *);

#include "gen/jni_stubs.inc"

__asm__(".text\n.balign 8\n"
        ".globl bridge_return\n.hidden bridge_return\n"
        "bridge_return: hvc #" BRIDGE_STRING(BRIDGE_HVC_RETURN) "\n");
extern const char bridge_return[] __attribute__((visibility("hidden")));
extern const char bridge_env_stubs[] __attribute__((visibility("hidden")));
extern const char bridge_vm_stubs[] __attribute__((visibility("hidden")));

int main(void) {
    const struct bridge_host host = {
        .version = BRIDGE_HOST_VERSION,
        .return_address = (uintptr_t)bridge_return,
        .env_stubs = (uintptr_t)bridge_env_stubs,
        .vm_stubs = (uintptr_t)bridge_vm_stubs,
        .dlopen = (uintptr_t)dlopen,
        .dlsym = (uintptr_t)dlsym,
        .dlclose = (uintptr_t)dlclose,
        .dlerror = (uintptr_t)dlerror,
        .android_dlopen_ext = (uintptr_t)android_dlopen_ext,
        .android_create_namespace = (uintptr_t)android_create_namespace,
        .android_link_namespaces = (uintptr_t)android_link_namespaces,
        .android_init_anonymous_namespace = (uintptr_t)android_init_anonymous_namespace,
        .android_get_exported_namespace = (uintptr_t)android_get_exported_namespace,
    };
    // The bridge copies the table and leaves this frame alone until the process exits: then it runs
    // the thread on from here with a status, so that the C library ends as programs' do.
    register uint64_t x0 __asm__("x0") = (uintptr_t)&host;
    __asm__ volatile("hvc #" BRIDGE_STRING(BRIDGE_HVC_READY) : "+r"(x0) : : "memory");
    return (int)x0;
}
