// The startup program of tests/perf/bench.py: prints one line through stdio and exits. With "-q"
// it prints nothing, for the cases that start it many times (micro.c's exec cases).
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "-q")) return 0;
    puts("hello");
    return 0;
}
