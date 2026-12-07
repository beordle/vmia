#include <CoreGraphics/CGGeometry.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

extern int sandbox_check(pid_t, const char *, int, ...);

static int install_policy(const char *path) {
    const char *filename = strrchr(path, '/');
    if (!filename) return 1;
    struct SandboxProfile;
    void *library = dlopen("/usr/lib/libsandbox.1.dylib", RTLD_LAZY);
    if (!library) return 1;
    struct SandboxProfile *(*compile)(const char *, void *, char **) = dlsym(library, "sandbox_compile_string");
    int (*apply)(struct SandboxProfile *) = dlsym(library, "sandbox_apply");
    void (*release)(struct SandboxProfile *) = dlsym(library, "sandbox_free_profile");
    if (!compile || !apply || !release) return 1;
    char source[4096];
    int length = snprintf(source, sizeof(source),
        "(version 1) (allow default) (allow file-write-setugid job-creation system-kas-info) "
        "(deny file-map-executable (regex #\"^%.*s/libffi-trampolin[a-f]s[.]dylib$\")) "
        "(allow file-map-executable (system-attribute apple-internal))",
        (int)(filename - path), path);
    if (length < 0 || (size_t)length >= sizeof(source)) return 1;
    char *error = NULL;
    struct SandboxProfile *profile = compile(source, NULL, &error);
    if (!profile) return 1;
    int result = apply(profile);
    release(profile);
    return result;
}

int main(void) {
    enum { SANDBOX_FILTER_PATH = 1 };
    // These Apple-signed libraries reside on disk outside the dyld cache.
    static const char bridge_support[] = "/System/Library/Frameworks/CoreGraphics.framework/Versions/A/"
                                         "Resources/BridgeSupport/CoreGraphics.dylib";
    int allowed = open(bridge_support, O_RDONLY);
    int denied = open("/usr/lib/libffi-trampolines.dylib", O_RDONLY);
    char allowed_path[1024], denied_path[1024];
    if (allowed < 0 || denied < 0 || fcntl(allowed, F_GETPATH, allowed_path) ||
        fcntl(denied, F_GETPATH, denied_path) || install_policy(denied_path)) return 2;

    if (sandbox_check(getpid(), "file-map-executable", SANDBOX_FILTER_PATH, allowed_path) != 0 ||
        sandbox_check(getpid(), "file-map-executable", SANDBOX_FILTER_PATH, denied_path) != 1) return 3;
    size_t page = (size_t)getpagesize();
    if (mmap(NULL, page, PROT_READ | PROT_EXEC, MAP_PRIVATE, denied, 0) != MAP_FAILED || errno != EPERM) return 4;
    void *readable = mmap(NULL, page, PROT_READ, MAP_PRIVATE, denied, 0);
    if (readable == MAP_FAILED || munmap(readable, page) || close(denied) || close(allowed)) return 5;

    // These calls go through the installed system's dyld and validate both its mapping and diagnostics.
    void *handle = dlopen(allowed_path, RTLD_NOW | RTLD_LOCAL);
    CGPoint (*make_point)(CGFloat, CGFloat) = handle ? dlsym(handle, "CGPointMake") : NULL;
    CGPoint point = make_point ? make_point(3.5, -7) : (CGPoint){0};
    if (!make_point || point.x != 3.5 || point.y != -7) {
        const char *error = dlerror();
        fprintf(stderr, "allowed library failed: %s\n", error ? error : "unexpected library result");
        return 6;
    }
    if (dlopen(denied_path, RTLD_NOW | RTLD_LOCAL)) return 7;
    const char *error = dlerror();
    if (!error || !strstr(error, "file system sandbox blocked mmap")) {
        fprintf(stderr, "denied library: %s\n", error ? error : "missing diagnostic");
        return 8;
    }
    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) != sizeof(message) - 1;
}
