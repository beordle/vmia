#include <dlfcn.h>
#include <stdio.h>

int main(int argc, char **argv) {
    if (argc != 2) {
        fputs("usage: dlopen_main PATH_TO_LIBRARY\n", stderr);
        return 2;
    }
    void *already_loaded = dlopen(argv[1], RTLD_NOW | RTLD_NOLOAD);
    if (already_loaded) {
        dlclose(already_loaded);
        fputs("library was already loaded before the test\n", stderr);
        return 1;
    }
    void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library) {
        fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return 1;
    }
    int (*next)(void) = (int (*)(void))dlsym(library, "fixture_next");
    if (!next) {
        fprintf(stderr, "dlsym failed: %s\n", dlerror());
        dlclose(library);
        return 1;
    }
    int first = next();
    int second = next();
    if (dlclose(library) || first != 41 || second != 42) {
        fprintf(stderr, "unexpected library state: %d %d\n", first, second);
        return 1;
    }
    puts("dlopen: 41 42");
    return 0;
}
