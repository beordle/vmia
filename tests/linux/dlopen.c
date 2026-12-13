// A program that loads a library at run time (dlopen), for tests/linux/run.sh: the engine runs
// code the dynamic linker mapped after start, including at a shifted address and in a fork child.
//
//   dlopen PROGRAM: dlopen LIBRARY [shift|fork|many]
//                                    prints "function ADDRESS" (the library's library_value) and
//                                    "value N" (what it returns); with `shift`, maps 64 pages first,
//                                    so that the library goes to another address; with `fork`, a
//                                    child calls it first and prints "child value N"
//   many: load LIBRARY.0 through LIBRARY.159 before fork and LIBRARY.160 in the child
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
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

// Distinct files, so the dynamic loader cannot reuse an existing mapping. Keep all the
// handles open across fork, then have the child call old code and load another image.
static int load_copy(const char *path, int index) {
    char name[4096];
    if (snprintf(name, sizeof(name), "%s.%d", path, index) >= (int)sizeof(name)) return 1;
    void *library = dlopen(name, RTLD_NOW);
    int (*value)(int) = library ? (int (*)(int))dlsym(library, "library_value") : NULL;
    if (!value) {
        fprintf(stderr, "dlopen copy %d: %s\n", index, dlerror());
        return 1;
    }
    return value(10) != 1;
}

int main(int argc, char **argv) {
    const char *mode = argc == 3 ? argv[2] : "";
    int many = !strcmp(mode, "many");
    if (argc != 2 && !many && strcmp(mode, "shift") && strcmp(mode, "fork")) return 2;
    for (int page = 0; !strcmp(mode, "shift") && page < 64; ++page)
        if (mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED) return 1;
    void *library = dlopen(argv[1], RTLD_NOW);
    int (*value)(int) = library ? (int (*)(int))dlsym(library, "library_value") : NULL;
    if (!value) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 1;
    }
    if (many)
        for (int i = 0; i < 160; ++i)
            if (load_copy(argv[1], i)) return 1;
    if (many || !strcmp(mode, "fork")) {
        fflush(stdout);
        pid_t child = fork();
        if (child < 0) return 1;
        if (!child) {
            if (many && load_copy(argv[1], 160)) _exit(1);
            printf("child value %d\n", value(10));
            fflush(stdout);
            _exit(0);
        }
        int status;
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) return 1;
    }
    printf("function %p\n", (void *)value);
    printf("value %d\n", value(10));
    return 0;
}
#endif
