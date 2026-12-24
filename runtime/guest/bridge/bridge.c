// NativeBridgeItf, what Android's libnativebridge calls (bridge.h; refactor/60-native-bridge.md,
// section 2.2). The zygote loads the library and asks isCompatibleWith; initialize runs once, on
// the main thread of an app's process whose instruction set is arm64. Everything about AArch64
// libraries is asked of their own dynamic linker.

#include "bridge.h"

// ---- libnativebridge's structures (version 5) -------------------------------------------------------------

typedef struct {
    const char *os_arch, *cpu_abi, *cpu_abi2;
    const char **supported_abis;
    int32_t abi_count;
} NativeBridgeRuntimeValues;

typedef bool (*NativeBridgeSignalHandler)(int signal, void *info, void *context);

typedef struct {
    uint32_t version;
    bool (*initialize)(const BridgeRuntime *runtime, const char *private_directory, const char *instruction_set);
    void *(*loadLibrary)(const char *path, int flags);
    void *(*getTrampoline)(void *handle, const char *name, const char *shorty, uint32_t length);
    bool (*isSupported)(const char *path);
    const NativeBridgeRuntimeValues *(*getAppEnv)(const char *instruction_set);
    bool (*isCompatibleWith)(uint32_t version);
    NativeBridgeSignalHandler (*getSignalHandler)(int signal);
    int (*unloadLibrary)(void *handle);
    const char *(*getError)(void);
    bool (*isPathSupported)(const char *paths);
    bool (*initAnonymousNamespace)(const char *public_libraries, const char *paths);
    void *(*createNamespace)(const char *name, const char *ld_library_path, const char *default_library_path, uint64_t type,
                             const char *permitted_path, void *parent);
    bool (*linkNamespaces)(void *from, void *to, const char *libraries);
    void *(*loadLibraryExt)(const char *path, int flags, void *namespace);
    void *(*getVendorNamespace)(void);
    void *(*getExportedNamespace)(const char *name);
} NativeBridgeCallbacks;

enum { INTERFACE_VERSION = 5 };

// ---- Calls of the AArch64 linker --------------------------------------------------------------------------------

static char last_error[512]; // for getError, which copies it at once

static ArmThread *linker_thread(void) {
    ArmThread *thread = bridge.host.version ? arm_thread() : NULL;
    if (thread) return thread;
    static const char text[] = "vmia-bridge: AArch64 libraries are loaded on the main thread only";
    memcpy(last_error, text, sizeof(text));
    bridge_log(BRIDGE_ERROR, "a library asked for on a thread with no AArch64 side: only the main thread has one yet");
    return NULL;
}

static uint64_t linker(ArmThread *thread, uint64_t function, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e,
                       uint64_t f) {
    last_error[0] = 0;
    return arm_call6(thread, function, a, b, c, d, e, f);
}

// The linker's own words for a failure, kept until getError asks: the thread that asks may be another.
static void keep_error(ArmThread *thread) {
    const char *error = (const char *)(uintptr_t)arm_call6(thread, bridge.host.dlerror, 0, 0, 0, 0, 0, 0);
    size_t length = error ? strlen(error) : 0;
    if (length >= sizeof(last_error)) length = sizeof(last_error) - 1;
    memcpy(last_error, error, length);
    last_error[length] = 0;
}

static void *bridge_load_library_ext(const char *path, int flags, void *namespace) {
    ArmThread *thread = linker_thread();
    if (!thread) return NULL;
    // android_dlextinfo: flags, reserved_addr, reserved_size, relro_fd and library_fd, library_fd_offset,
    // library_namespace.
    const uint64_t info[6] = {0x200 /* ANDROID_DLEXT_USE_NAMESPACE */, 0, 0, 0, 0, (uintptr_t)namespace};
    uint64_t handle = linker(thread, bridge.host.android_dlopen_ext, (uintptr_t)path, (uint32_t)flags,
                             namespace ? (uintptr_t)info : 0, 0, 0, 0);
    if (!handle) {
        keep_error(thread);
        bridge_log(BRIDGE_WARN, "%s: %s", path ? path : "(the program)", last_error);
    }
    return (void *)(uintptr_t)handle;
}

static void *bridge_load_library(const char *path, int flags) { return bridge_load_library_ext(path, flags, NULL); }

static int bridge_unload_library(void *handle) {
    ArmThread *thread = linker_thread();
    if (!thread) return -1;
    int result = (int)linker(thread, bridge.host.dlclose, (uintptr_t)handle, 0, 0, 0, 0, 0);
    if (result) keep_error(thread);
    return result;
}

static void *bridge_get_trampoline(void *handle, const char *name, const char *shorty, uint32_t length) {
    (void)length;
    ArmThread *thread = linker_thread();
    if (!thread) return NULL;
    uint64_t function = linker(thread, bridge.host.dlsym, (uintptr_t)handle, (uintptr_t)name, 0, 0, 0, 0);
    if (!function) {
        keep_error(thread);
        return NULL;
    }
    if (shorty) return entry_get(ENTRY_NATIVE_METHOD, function, shorty);
    if (!strcmp(name, "JNI_OnLoad") || !strcmp(name, "JNI_OnUnload")) return entry_get(ENTRY_JNI_ONLOAD, function, "");
    // Nothing says what its arguments are (NativeActivity's entry point: section 7.4, step 2).
    bridge_log(BRIDGE_ERROR, "%s: a function whose signature is not known", name);
    return NULL;
}

static const char *bridge_get_error(void) { return last_error[0] ? last_error : NULL; }

static bool bridge_init_anonymous_namespace(const char *libraries, const char *paths) {
    ArmThread *thread = linker_thread();
    if (!thread) return false;
    bool done = linker(thread, bridge.host.android_init_anonymous_namespace, (uintptr_t)libraries, (uintptr_t)paths, 0, 0, 0, 0) & 1;
    if (!done) keep_error(thread);
    return done;
}

static void *bridge_create_namespace(const char *name, const char *ld_library_path, const char *default_library_path,
                                     uint64_t type, const char *permitted_path, void *parent) {
    ArmThread *thread = linker_thread();
    if (!thread) return NULL;
    uint64_t namespace = linker(thread, bridge.host.android_create_namespace, (uintptr_t)name, (uintptr_t)ld_library_path,
                                (uintptr_t)default_library_path, type, (uintptr_t)permitted_path, (uintptr_t)parent);
    if (!namespace) keep_error(thread);
    return (void *)(uintptr_t)namespace;
}

static bool bridge_link_namespaces(void *from, void *to, const char *libraries) {
    ArmThread *thread = linker_thread();
    if (!thread) return false;
    bool done = linker(thread, bridge.host.android_link_namespaces, (uintptr_t)from, (uintptr_t)to, (uintptr_t)libraries, 0, 0, 0) & 1;
    if (!done) keep_error(thread);
    return done;
}

static void *bridge_get_exported_namespace(const char *name) {
    ArmThread *thread = linker_thread();
    return thread ? (void *)(uintptr_t)linker(thread, bridge.host.android_get_exported_namespace, (uintptr_t)name, 0, 0, 0, 0, 0)
                  : NULL;
}

static void *bridge_get_vendor_namespace(void) { return NULL; } // asked for by no caller since version 5

// ---- What libraries are AArch64's ----------------------------------------------------------------------------------

static const char *find_text(const char *text, size_t length, const char *wanted) {
    size_t size = strlen(wanted);
    for (size_t i = 0; i + size <= length; ++i)
        if (!memcmp(text + i, wanted, size)) return text + i;
    return NULL;
}

static bool is_arm_library(int directory, const char *path) {
    int file = (int)gles_sys6(SYS_OPENAT, directory, (long)path, GLES_O_CLOEXEC, 0, 0, 0);
    if (file < 0) return false;
    unsigned char header[20];
    bool arm = gles_sys6(0 /* read */, file, (long)header, sizeof(header), 0, 0, 0) == sizeof(header) &&
               !memcmp(header, "\177ELF\2\1", 6) && header[18] == 183 /* EM_AARCH64 */ && header[19] == 0;
    sys_close(file);
    return arm;
}

// Inside an APK a library's path is ".../base.apk!/lib/arm64-v8a/libname.so".
static const char apk_directory[] = "!/lib/arm64-v8a";

static bool bridge_is_supported(const char *path) {
    return path && (find_text(path, strlen(path), apk_directory) || is_arm_library(GLES_AT_FDCWD, path));
}

static bool has_arm_library(const char *path) {
    long directory = gles_sys6(SYS_OPENAT, GLES_AT_FDCWD, (long)path, 0200000 /* O_DIRECTORY */ | GLES_O_CLOEXEC, 0, 0, 0);
    if (directory < 0) return false;
    bool found = false;
    _Alignas(8) char entries[2048];
    long size;
    while (!found && (size = gles_sys6(217 /* getdents64 */, directory, (long)entries, sizeof(entries), 0, 0, 0)) > 0) {
        for (long at = 0; at < size && !found;) {
            uint16_t length;
            memcpy(&length, entries + at + 16, sizeof(length));
            const char *name = entries + at + 19;
            size_t name_length = strlen(name);
            if (name_length > 3 && !strcmp(name + name_length - 3, ".so")) found = is_arm_library((int)directory, name);
            at += length;
        }
    }
    sys_close((int)directory);
    return found;
}

// A class loader's library path: directories, and places in APKs, separated by colons.
static bool bridge_is_path_supported(const char *paths) {
    while (paths && *paths) {
        size_t length = 0;
        while (paths[length] && paths[length] != ':') ++length;
        char path[1024];
        if (find_text(paths, length, apk_directory)) return true;
        if (length && length < sizeof(path)) {
            memcpy(path, paths, length);
            path[length] = 0;
            if (has_arm_library(path)) return true;
        }
        paths += length + (paths[length] == ':');
    }
    return false;
}

// ---- The process ----------------------------------------------------------------------------------------------------

static bool bridge_is_compatible_with(uint32_t version) { return version <= INTERFACE_VERSION && bridge_available(); }

// The AArch64 half's files are in the directory arm64 beside the library.
static bool find_directory(void) {
    static const char name[] = "arm64";
    Dl_info library;
    size_t length = dladdr(&bridge, &library) && library.dli_fname ? strlen(library.dli_fname) : 0;
    while (length && library.dli_fname[length - 1] != '/') --length;
    if (!length || length + sizeof(name) > sizeof(bridge.directory)) return false;
    memcpy(bridge.directory, library.dli_fname, length);
    memcpy(bridge.directory + length, name, sizeof(name));
    return true;
}

static bool bridge_initialize(const BridgeRuntime *runtime, const char *private_directory, const char *instruction_set) {
    (void)private_directory; // nothing is kept there: VMIA keeps the translations
    if (bridge.host.version) return true;
    if (!instruction_set || strcmp(instruction_set, "arm64")) {
        bridge_log(BRIDGE_ERROR, "instruction set %s is not arm64", instruction_set ? instruction_set : "(none)");
        return false;
    }
    if (!runtime) return false;
    if (!find_directory()) {
        bridge_log(BRIDGE_ERROR, "the library does not find its own file");
        return false;
    }
    bridge.runtime = runtime;
    if (!arm_start()) return false;
    jni_init();
    bridge_log(BRIDGE_INFO, "AArch64 libraries run in this process (%s)", bridge.directory);
    return true;
}

static const NativeBridgeRuntimeValues *bridge_get_app_env(const char *instruction_set) {
    static const char *abis[] = {"arm64-v8a"};
    static const NativeBridgeRuntimeValues values = {
        .os_arch = "aarch64", .cpu_abi = "arm64-v8a", .cpu_abi2 = "", .supported_abis = abis, .abi_count = 1};
    return instruction_set && !strcmp(instruction_set, "arm64") ? &values : NULL;
}

static NativeBridgeSignalHandler bridge_get_signal_handler(int signal) {
    switch (signal) {
    case 4: case 5: case 7: case 8: case 11: return arm_report_fault; // ILL, TRAP, BUS, FPE, SEGV
    default: return NULL;
    }
}

__attribute__((visibility("default"))) const NativeBridgeCallbacks NativeBridgeItf = {
    .version = INTERFACE_VERSION,
    .initialize = bridge_initialize,
    .loadLibrary = bridge_load_library,
    .getTrampoline = bridge_get_trampoline,
    .isSupported = bridge_is_supported,
    .getAppEnv = bridge_get_app_env,
    .isCompatibleWith = bridge_is_compatible_with,
    .getSignalHandler = bridge_get_signal_handler,
    .unloadLibrary = bridge_unload_library,
    .getError = bridge_get_error,
    .isPathSupported = bridge_is_path_supported,
    .initAnonymousNamespace = bridge_init_anonymous_namespace,
    .createNamespace = bridge_create_namespace,
    .linkNamespaces = bridge_link_namespaces,
    .loadLibraryExt = bridge_load_library_ext,
    .getVendorNamespace = bridge_get_vendor_namespace,
    .getExportedNamespace = bridge_get_exported_namespace,
};
