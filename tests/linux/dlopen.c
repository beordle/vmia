// A program that loads a library at run time (dlopen), for tests/linux/run.sh: the engine runs
// code the dynamic linker mapped after start, including at a shifted address and in a fork child.
//
//   dlopen PROGRAM: dlopen LIBRARY [shift|fork]
//                                    prints "function ADDRESS" (the library's library_value) and
//                                    "value N" (what it returns); with `shift`, maps 64 pages first,
//                                    so that the library goes to another address; with `fork`, a
//                                    child calls it first and prints "child value N"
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

int main(int argc, char **argv) {
    const char *mode = argc == 3 ? argv[2] : "";
    if (argc != 2 && !(argc == 3 && (!strcmp(mode, "shift") || !strcmp(mode, "fork")))) return 2;
    for (int page = 0; !strcmp(mode, "shift") && page < 64; ++page)
        if (mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED) return 1;
    void *library = dlopen(argv[1], RTLD_NOW);
    int (*value)(int) = library ? (int (*)(int))dlsym(library, "library_value") : NULL;
    if (!value) {
        fprintf(stderr, "dlopen: %s\n", dlerror());
        return 1;
    }
    if (!strcmp(mode, "fork")) {
        fflush(stdout);
        pid_t child = fork();
        if (child < 0) return 1;
        if (!child) {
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
