#include <dlfcn.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <sys/utsname.h>
#include <unistd.h>

extern int __sysctlbyname(const char *name, size_t length, void *old_value, size_t *old_length,
                          const void *new_value, size_t new_length);

static int install_policy(void) {
    struct SandboxProfile;
    void *library = dlopen("/usr/lib/libsandbox.1.dylib", RTLD_LAZY);
    if (!library) return 1;
    struct SandboxProfile *(*compile)(const char *, void *, char **) = dlsym(library, "sandbox_compile_string");
    int (*apply)(struct SandboxProfile *) = dlsym(library, "sandbox_apply");
    void (*release)(struct SandboxProfile *) = dlsym(library, "sandbox_free_profile");
    if (!compile || !apply || !release) return 1;

    const char source[] =
        "(version 1) (allow default) (allow file-write-setugid job-creation system-kas-info) "
        "(deny sysctl-write) (allow sysctl-write (sysctl-name \"hw.mempath\")) "
        "(allow sysctl-read) (deny sysctl-read (sysctl-name \"kern.ostype\")) "
        "(deny sysctl-read (sysctl-name \"hw.pagesize\")) (deny dynamic-code-generation)";
    char *error = NULL;
    struct SandboxProfile *profile = compile(source, NULL, &error);
    if (!profile) {
        if (error) fprintf(stderr, "%s\n", error);
        return 1;
    }
    int result = apply(profile);
    release(profile);
    return result;
}

int main(void) {
    int ostype_mib[] = { CTL_KERN, KERN_OSTYPE };
    char ostype[32];
    size_t ostype_size = sizeof(ostype);
    if (sysctl(ostype_mib, 2, ostype, &ostype_size, NULL, 0) ||
        ostype_size != sizeof("Darwin") || strcmp(ostype, "Darwin")) return 8;
    ostype_size = sizeof(ostype);
    if (sysctlbyname("kern.ostype", ostype, &ostype_size, NULL, 0) ||
        ostype_size != sizeof("Darwin") || strcmp(ostype, "Darwin")) return 9;

    struct utsname identity;
    if (uname(&identity) || strcmp(identity.sysname, "Darwin") ||
        !identity.release[0] || !identity.version[0]) return 10;

    const char hostname[] = "vmia-guest";
    const char hostname_key[] = "kern.hostname";
    const char new_hostname[] = "vmia-denied";
    int mib[CTL_MAXNAME];
    size_t count = sizeof(mib) / sizeof(*mib);
    if (getuid() || sysctlnametomib(hostname_key, mib, &count) ||
        sysctl(mib, (unsigned)count, NULL, NULL, (void *)hostname, sizeof(hostname))) return 1;

    if (install_policy()) return 2;
    int compat, page_mib[] = {CTL_HW, HW_PAGESIZE};
    size_t compat_size = sizeof(compat);
    if (sysctl(page_mib, 2, &compat, &compat_size, NULL, 0) ||
        compat_size != sizeof(compat) || compat != getpagesize()) return 12;
    uint64_t page_size;
    size_t wide_size = sizeof(page_size);
    if (sysctlbyname("hw.pagesize", &page_size, &wide_size, NULL, 0) != -1 || errno != EPERM) return 13;
    ostype_size = sizeof(ostype);
    if (sysctl(ostype_mib, 2, ostype, &ostype_size, NULL, 0) != -1 || errno != EPERM ||
        sysctlbyname("kern.ostype", ostype, &ostype_size, NULL, 0) != -1 || errno != EPERM) return 11;
    if (sysctl(mib, (unsigned)count, NULL, NULL, (void *)new_hostname, sizeof(new_hostname)) != -1 ||
        errno != EPERM ||
        __sysctlbyname(hostname_key, sizeof(hostname_key), NULL, NULL, new_hostname, sizeof(new_hostname)) != -1 || errno != EPERM) return 3;
    char value[128];
    size_t size = sizeof(value);
    if (sysctlbyname(hostname_key, value, &size, NULL, 0) || strcmp(value, hostname)) return 4;

    const char mempath[] = "/vmia-test-mempath";
    const char mempath_key[] = "hw.mempath";
    if (__sysctlbyname(mempath_key, strlen(mempath_key), NULL, NULL, mempath, sizeof(mempath))) return 5;
    count = sizeof(mib) / sizeof(*mib);
    size = sizeof(value);
    if (sysctlnametomib(mempath_key, mib, &count) ||
        sysctl(mib, (unsigned)count, value, &size, NULL, 0) || strcmp(value, mempath)) return 6;

    void *jit = mmap(NULL, (size_t)getpagesize(), PROT_READ | PROT_WRITE | PROT_EXEC,
                    MAP_ANON | MAP_PRIVATE | MAP_JIT, -1, 0);
    if (jit != MAP_FAILED || errno != EINVAL) return 7;

    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) != sizeof(message) - 1;
}
