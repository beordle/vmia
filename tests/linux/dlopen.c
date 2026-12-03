// A program that loads a library at run time (dlopen), for tests/linux/run.sh: the AOT engine
// translates the library when the dynamic linker maps it, as it does the program's own images.
//
//   dlopen PROGRAM: dlopen LIBRARY   prints "function ADDRESS" (the library's library_value) and
//                                    "value N" (what it returns)
//   built with -DLIBRARY_VALUE=N -shared: the library
#include <stdio.h>

#ifdef LIBRARY_VALUE
// Reached only through a pointer, which no symbol names: found through the library's unwind tables.
static int __attribute__((noinline)) twice(int x) { return 2 * x; }
static int (*volatile scale)(int) = twice;

int library_value(int x) {
    int sum = 0;
    for (int i = 0; i < x; ++i) sum += scale(i);
    return sum / (x * (x - 1)) * LIBRARY_VALUE; // the sum is x(x-1)
}
#else
#include <dlfcn.h>

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    void *library = dlopen(argv[1], RTLD_NOW);
    int (*value)(int) = library ? (int (*)(int))dlsym(library, "library_value") : NULL;
    if (!value) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 1;
    }
    printf("function %p\n", (void *)value);
    printf("value %d\n", value(10));
    return 0;
}
#endif
